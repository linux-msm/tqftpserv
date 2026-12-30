// SPDX-License-Identifier: BSD-3-Clause
/*
 * Copyright (c) 2019, Linaro Ltd.
 */
#define _GNU_SOURCE /* asprintf() */
#include <sys/stat.h>
#include <sys/types.h>
#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "translate.h"
#include "xz-decompress.h"
#include "zstd-decompress.h"

#define READONLY_PATH	"/readonly/firmware/image/"
#define READWRITE_PATH	"/readwrite/"
#define UPDATES_DIR	"updates/"
#define READONLY_FW_BASE	"/readonly/firmware/"
#define READONLY_MODEM_PATH	READONLY_FW_BASE "modem_pr"
#define READONLY_VENDOR_PATH		"/readonly/vendor/firmware/"
#define READONLY_VENDOR_MNT_PATH	"/readonly/vendor/firmware_mnt/image/"
#define READONLY_PREFIX			"/readonly"

#ifndef __ANDROID__
#define FIRMWARE_BASE	"/lib/firmware/"
#define TQFTPSERV_RW_DIR	"/var/lib/tqftpserv"
#else
#define FIRMWARE_BASE	"/vendor/firmware/"
#define TQFTPSERV_RW_DIR	"/data/vendor/tmp/tqftpserv"
#define FIRMWARE_MNT_PATH	"/vendor/firmware_mnt/"
#define DIRECT_VENDOR_FW_PATH	"/vendor/firmware/"
#define DIRECT_VENDOR_MNT_PATH	"/vendor/firmware_mnt/"
#endif

static int open_maybe_compressed(const char *path);

static void read_fw_path_from_sysfs(char *outbuffer, size_t bufsize)
{
	size_t pathsize;
	FILE *f = fopen("/sys/module/firmware_class/parameters/path", "rt");
	if (!f)
		return;
	pathsize = fread(outbuffer, sizeof(char), bufsize, f);
	fclose(f);
	if (pathsize == 0)
		return;
	/* truncate newline */
	outbuffer[pathsize - 1] = '\0';
}

/**
 * translate_readonly() - open "file" residing with remoteproc firmware
 * @file:	file requested, stripped of "/readonly/image/" prefix
 *
 * It is assumed that the readonly files requested by the client resides under
 * /lib/firmware in the same place as its associated remoteproc firmware.  This
 * function scans through all entries under /sys/class/remoteproc and read the
 * dirname of each "firmware" file in an attempt to find, and open(2), the
 * requested file.
 *
 * As these files are readonly, it's not possible to pass flags to open(2).
 *
 * Return: opened fd on success, -1 otherwise
 */
static int translate_readonly(const char *file)
{
	char firmware_value[PATH_MAX];
	char *firmware_value_copy = NULL;
	char *firmware_path;
	char firmware_attr[32];
	char path[PATH_MAX];
	char fw_sysfs_path[PATH_MAX];
	struct dirent *de;
	int firmware_fd;
	DIR *class_dir;
	int class_fd;
	ssize_t n;
	int fd = -1;

	read_fw_path_from_sysfs(fw_sysfs_path, sizeof(fw_sysfs_path));

	class_fd = open("/sys/class/remoteproc", O_RDONLY | O_DIRECTORY);
	if (class_fd < 0) {
		warn("failed to open remoteproc class");
		return -1;
	}

	class_dir = fdopendir(class_fd);
	if (!class_dir) {
		warn("failed to opendir");
		close(class_fd);
		return -1;
	}

	while ((de = readdir(class_dir)) != NULL) {
		if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
			continue;

		if (strlen(de->d_name) + sizeof("/firmware") > sizeof(firmware_attr))
			continue;
		strcpy(firmware_attr, de->d_name);
		strcat(firmware_attr, "/firmware");

		firmware_fd = openat(class_fd, firmware_attr, O_RDONLY);
		if (firmware_fd < 0)
			continue;

		n = read(firmware_fd, firmware_value, sizeof(firmware_value));
		close(firmware_fd);
		if (n < 0) {
			continue;
		}
		firmware_value[n] = '\0';

		firmware_value_copy = strdup(firmware_value);
		firmware_path = dirname(firmware_value_copy);

		/* first try path from sysfs */
		if ((strlen(fw_sysfs_path) > 0) &&
		    (strlen(fw_sysfs_path) + 1 + strlen(firmware_value) + 1 + strlen(file) + 1 < sizeof(path))) {
			strcpy(path, fw_sysfs_path);
			strcat(path, "/");
			strcat(path, firmware_path);
			strcat(path, "/");
			strcat(path, file);

			fd = open_maybe_compressed(path);
			if (fd >= 0)
				break;
			if (errno != ENOENT)
				warn("failed to open %s", path);
		}

		/* now try with base path */
		if (strlen(FIRMWARE_BASE) + strlen(UPDATES_DIR) + strlen(firmware_value) + 1 +
		    strlen(file) + 1 > sizeof(path))
			continue;

		strcpy(path, FIRMWARE_BASE);
		strcat(path, UPDATES_DIR);
		strcat(path, firmware_path);
		strcat(path, "/");
		strcat(path, file);

		fd = open_maybe_compressed(path);
		if (fd < 0) {
			strcpy(path, FIRMWARE_BASE);
			strcat(path, firmware_path);
			strcat(path, "/");
			strcat(path, file);

			fd = open_maybe_compressed(path);
		}
		if (fd >= 0)
			break;

		if (errno != ENOENT)
			warn("failed to open %s", path);
	}

	free(firmware_value_copy);
	closedir(class_dir);

	return fd;
}

#ifdef __ANDROID__
/**
 * translate_android_direct() - open the request path with /readonly stripped
 * @path:	sanitized absolute request path
 *
 * Modem firmware on Android requests files at the same paths those files
 * already occupy on the mounted non-Android firmware partitions, with only
 * a /readonly namespace prefix added. Open the partition mount point first
 * so the contents can be served without copying them next to a remoteproc
 * firmware-name directory.
 *
 * /readonly/firmware/ is opened under /vendor/firmware_mnt/, the modem
 * partition mount point. /firmware is often a symlink to that mount and is
 * not used. /readonly/vendor/firmware_mnt/ and /readonly/vendor/firmware/
 * already name mount-point or vendor paths after the prefix is stripped.
 *
 * Only those firmware paths are accepted, so a /readonly request cannot
 * name an arbitrary filesystem path.
 *
 * Return: opened fd on success, -1 otherwise
 */
static int translate_android_direct(const char *path)
{
	char direct[PATH_MAX];
	const char *rest;

	if (!strncmp(path, READONLY_FW_BASE, strlen(READONLY_FW_BASE))) {
		rest = path + strlen(READONLY_FW_BASE);
		if (strlen(FIRMWARE_MNT_PATH) + strlen(rest) + 1 > sizeof(direct)) {
			errno = ENAMETOOLONG;
			return -1;
		}
		strcpy(direct, FIRMWARE_MNT_PATH);
		strcat(direct, rest);
		return open_maybe_compressed(direct);
	}

	if (strncmp(path, READONLY_PREFIX "/", strlen(READONLY_PREFIX) + 1))
		return -1;

	rest = path + strlen(READONLY_PREFIX);

	if (strncmp(rest, DIRECT_VENDOR_FW_PATH, strlen(DIRECT_VENDOR_FW_PATH)) &&
	    strncmp(rest, DIRECT_VENDOR_MNT_PATH, strlen(DIRECT_VENDOR_MNT_PATH))) {
		errno = ENOENT;
		return -1;
	}

	return open_maybe_compressed(rest);
}
#endif

/**
 * translate_readwrite() - open "file" from the persistent readwrite directory
 * @file:	relative path of the requested file, with /readwrite/ stripped
 * @flags:	flags to be passed to open(2)
 *
 * Return: opened fd on success, -1 otherwise
 */
static int translate_readwrite(const char *file, int flags)
{
	int base;
	int ret;
	int fd;

	ret = mkdir(TQFTPSERV_RW_DIR, 0700);
	if (ret < 0 && errno != EEXIST) {
		warn("failed to create tqftpserv readwrite directory");
		return -1;
	}

	base = open(TQFTPSERV_RW_DIR, O_RDONLY | O_DIRECTORY);
	if (base < 0) {
		warn("failed to open tqftpserv readwrite directory");
		return -1;
	}

	fd = openat(base, file, flags, 0600);
	close(base);
	if (fd < 0)
		warn("failed to open %s", file);

	return fd;
}

/**
 * normalize_and_sanitize_path() - collapse repeated slashes, then sanitize
 * @path:	path requested by the client
 * @out:	buffer to hold the normalized path
 * @out_sz:	size of @out
 *
 * Some modem firmware constructs request paths with consecutive slashes,
 * for example "/readwrite//safe/sfs/uim/simlock/..." (a leading slash on
 * the remainder joined onto the "/readwrite/" prefix). sanitize_path()
 * rejects empty components, so such requests failed with
 * TFTP_ERROR_EACCESS instead of being served, or cleanly returning
 * ENOENT when the file does not exist.
 *
 * Collapsing each run of slashes to a single slash before sanitizing keeps
 * the protection sanitize_path() provides: "/readwrite//etc/passwd"
 * becomes "/readwrite/etc/passwd", whose remainder after stripping the
 * namespace prefix ("etc/passwd") stays relative to the namespace base
 * directory instead of becoming absolute. ".." components are still
 * rejected by sanitize_path() on the normalized path.
 *
 * Return: 0 if the path is safe, -1 if it is too long or unsafe
 */
int normalize_and_sanitize_path(const char *path, char *out, size_t out_sz)
{
	const char *p = path;
	size_t i = 0;
	bool prev_slash = false;

	if (!path || !out || out_sz == 0)
		return -1;

	while (*p) {
		if (*p == '/') {
			if (!prev_slash) {
				if (i + 1 >= out_sz)
					return -1;
				out[i++] = '/';
				prev_slash = true;
			}
		} else {
			if (i + 1 >= out_sz)
				return -1;
			out[i++] = *p;
			prev_slash = false;
		}
		p++;
	}
	out[i] = '\0';

	return sanitize_path(out);
}

/**
 * sanitize_path() - check a requested path for directory traversal
 * @path:	path to check
 *
 * Rejects any ".." path component, whether leading, in the middle or
 * trailing. Also rejects an empty path component (a "//" sequence): once
 * the namespace prefix is stripped, a leading slash in the remainder
 * would turn the openat(2) in translate_readwrite() into an absolute
 * open that escapes the readwrite directory (e.g. "/readwrite//etc/passwd"
 * strips to "/etc/passwd"). Requests are always absolute, so a single
 * leading slash is expected and allowed; every interior component must be
 * non-empty. Applied uniformly to every namespace served.
 *
 * Return: 0 if the path is safe, -1 if it attempts traversal
 */
int sanitize_path(const char *path)
{
	const char *p = path;

	/* Requests are absolute; consume the expected single leading slash. */
	if (*p == '/')
		p++;

	while (*p) {
		/* Empty component ("//"): would yield an absolute openat path. */
		if (*p == '/')
			return -1;

		if (p[0] == '.' && p[1] == '.' &&
		    (p[2] == '/' || p[2] == '\0'))
			return -1;

		p = strchr(p, '/');
		if (!p)
			break;
		p++;
	}

	return 0;
}

/**
 * translate_open() - open file after translating path
 *
 * On Android, first tries the firmware partition mount points, so
 * /readonly/firmware/image/ is opened under /vendor/firmware_mnt/image/.
 * Strips /readonly/firmware/image/ and searches among remoteproc firmware.
 * Strips /readonly/firmware/modem_pr and searches among remoteproc firmware
 * using the modem_pr relative path (e.g., maps to READONLY_FW_BASE/<fw_dir>/modem_pr/...).
 * Strips /readonly/vendor/firmware/ and /readonly/vendor/firmware_mnt/image/
 * and searches among remoteproc firmware.
 * Replaces /readwrite/ with a persistent directory.
 */
int translate_open(const char *path, int flags)
{
#ifdef __ANDROID__
	int fd;
#endif

	if (sanitize_path(path) < 0) {
		warnx("path traversal attempt rejected: %s", path);
		errno = EACCES;
		return -1;
	}

#ifdef __ANDROID__
	if ((flags & O_ACCMODE) == O_RDONLY) {
		fd = translate_android_direct(path);
		if (fd >= 0)
			return fd;
	}
#endif

	if (!strncmp(path, READONLY_PATH, strlen(READONLY_PATH)))
		return translate_readonly(path + strlen(READONLY_PATH));
	else if (!strncmp(path, READONLY_MODEM_PATH, strlen(READONLY_MODEM_PATH)))
		return translate_readonly(path + strlen(READONLY_FW_BASE));
	else if (!strncmp(path, READWRITE_PATH, strlen(READWRITE_PATH)))
		return translate_readwrite(path + strlen(READWRITE_PATH), flags);
	else if (!strncmp(path, READONLY_VENDOR_MNT_PATH, strlen(READONLY_VENDOR_MNT_PATH)))
		return translate_readonly(path + strlen(READONLY_VENDOR_MNT_PATH));
	else if (!strncmp(path, READONLY_VENDOR_PATH, strlen(READONLY_VENDOR_PATH)))
		return translate_readonly(path + strlen(READONLY_VENDOR_PATH));

	fprintf(stderr, "invalid path %s, rejecting\n", path);
	errno = ENOENT;
	return -1;
}

/* linux-firmware uses .xz as file extension */
#define XZ_EXTENSION ".xz"
/* linux-firmware uses .zst as file extension */
#define ZSTD_EXTENSION ".zst"

/**
 * open_maybe_compressed() - open a file and maybe decompress it if necessary
 * @filename:	path to a file that may be compressed (should not include compression format extension)
 *
 * Return: opened fd on success, -1 on error
 */
static int open_maybe_compressed(const char *path)
{
	char *path_with_extension = NULL;
	int fd = -1;
	int ret;

	if (access(path, F_OK) == 0)
		return open(path, O_RDONLY);

	ret = asprintf(&path_with_extension, "%s%s", path, XZ_EXTENSION);
	if (ret < 0)
		return ret;

	if (access(path_with_extension, F_OK) == 0)
		fd = xz_decompress_file(path_with_extension);

	free(path_with_extension);

	if (fd != -1)
		return fd;

	ret = asprintf(&path_with_extension, "%s%s", path, ZSTD_EXTENSION);
	if (ret < 0)
		return ret;

	if (access(path_with_extension, F_OK) == 0)
		fd = zstd_decompress_file(path_with_extension);

	free(path_with_extension);

	return fd;
}
