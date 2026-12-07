/*
 * haotian-resources-gpu.c
 *
 * Lightweight LD_PRELOAD compatibility shim for GNOME Resources (v51.x) on
 * Xiaomi 15 Pro (SM8750 / Adreno 830).
 *
 * Works strictly in tandem with real kernel sysfs telemetry exposed by
 * haotian_sensors.ko on /sys/class/drm/card1/device:
 *   - Fixes GNOME Resources' single-character glob bug (`/hwmon/hwmon?` misses
 *     2-digit hwmon indices such as `hwmon59` on Qualcomm SoCs with 50+ TSENS
 *     thermal zones) by aliasing the real GPU hwmon dir as `hwmon0` inside the
 *     `resources` process only.
 *   - Works around GNOME Resources' OtherGpu::name()/get_vendor() only reading
 *     PCI_ID + /usr/share/hwdata/pci.ids (ignoring DeviceTree OF_COMPATIBLE)
 *     by appending Qualcomm's PCI vendor ID (17cb:8300) to card1/device/uevent
 *     and registering 17cb:8300 = "Qualcomm Adreno 830" in an in-memory copy
 *     of pci.ids inside the `resources` process only.
 *
 * All metrics (GPU usage %, VRAM used/total, GPU temperature, GPU clock Hz)
 * come 100% live from real kernel sysfs.
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static bool g_enabled = false;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

#define MAX_TRACKED_DIRS 16
static DIR *g_gpu_hwmon_dirs[MAX_TRACKED_DIRS];
static char g_real_hwmon_name[64] = "";

static int (*real_open)(const char *, int, ...) = NULL;
static int (*real_open64)(const char *, int, ...) = NULL;
static int (*real_openat)(int, const char *, int, ...) = NULL;
static int (*real_openat64)(int, const char *, int, ...) = NULL;
static DIR *(*real_opendir)(const char *) = NULL;
static int (*real_closedir)(DIR *) = NULL;
static struct dirent *(*real_readdir)(DIR *) = NULL;
static struct dirent64 *(*real_readdir64)(DIR *) = NULL;
static int (*real_stat)(const char *, struct stat *) = NULL;
static int (*real_stat64)(const char *, struct stat64 *) = NULL;
static int (*real_lstat)(const char *, struct stat *) = NULL;
static int (*real_lstat64)(const char *, struct stat64 *) = NULL;
static int (*real_fstatat)(int, const char *, struct stat *, int) = NULL;
static int (*real_fstatat64)(int, const char *, struct stat64 *, int) = NULL;
static int (*real_statx)(int, const char *, int, unsigned int, struct statx *) = NULL;
static ssize_t (*real_readlink)(const char *, char *, size_t) = NULL;
static ssize_t (*real_readlinkat)(int, const char *, char *, size_t) = NULL;

static void resolve_syms(void)
{
	if (real_open)
		return;
	real_open = dlsym(RTLD_NEXT, "open");
	real_open64 = dlsym(RTLD_NEXT, "open64");
	real_openat = dlsym(RTLD_NEXT, "openat");
	real_openat64 = dlsym(RTLD_NEXT, "openat64");
	real_opendir = dlsym(RTLD_NEXT, "opendir");
	real_closedir = dlsym(RTLD_NEXT, "closedir");
	real_readdir = dlsym(RTLD_NEXT, "readdir");
	real_readdir64 = dlsym(RTLD_NEXT, "readdir64");
	real_stat = dlsym(RTLD_NEXT, "stat");
	real_stat64 = dlsym(RTLD_NEXT, "stat64");
	real_lstat = dlsym(RTLD_NEXT, "lstat");
	real_lstat64 = dlsym(RTLD_NEXT, "lstat64");
	real_fstatat = dlsym(RTLD_NEXT, "fstatat");
	real_fstatat64 = dlsym(RTLD_NEXT, "fstatat64");
	real_statx = dlsym(RTLD_NEXT, "statx");
	real_readlink = dlsym(RTLD_NEXT, "readlink");
	real_readlinkat = dlsym(RTLD_NEXT, "readlinkat");
}

__attribute__((constructor))
static void haotian_shim_init(void)
{
	resolve_syms();
	if (program_invocation_short_name &&
	    strcmp(program_invocation_short_name, "resources") == 0) {
		g_enabled = true;
	}
}

static bool is_gpu_hwmon_dir_path(const char *path)
{
	if (!path)
		return false;
	return strcmp(path, "/sys/class/drm/card1/device/hwmon") == 0 ||
	       strcmp(path, "/sys/class/drm/card1/device/hwmon/") == 0 ||
	       strstr(path, "/ae01000.display-controller/hwmon") != NULL;
}

static bool is_gpu_uevent_path(const char *path)
{
	if (!path)
		return false;
	return strcmp(path, "/sys/class/drm/card1/device/uevent") == 0 ||
	       strstr(path, "/ae01000.display-controller/uevent") != NULL;
}

static bool is_pci_ids_path(const char *path)
{
	if (!path)
		return false;
	return strcmp(path, "/usr/share/hwdata/pci.ids") == 0 ||
	       strcmp(path, "/run/host/usr/share/hwdata/pci.ids") == 0;
}

static bool is_multidigit_hwmon(const char *name)
{
	const char *p;

	if (strncmp(name, "hwmon", 5) != 0)
		return false;
	p = name + 5;
	if (!p[0] || !p[1])
		return false;
	while (*p) {
		if (*p < '0' || *p > '9')
			return false;
		p++;
	}
	return true;
}

static void save_real_hwmon_name(const char *name)
{
	size_t n = strnlen(name, sizeof(g_real_hwmon_name) - 1);

	pthread_mutex_lock(&g_lock);
	memcpy(g_real_hwmon_name, name, n);
	g_real_hwmon_name[n] = '\0';
	pthread_mutex_unlock(&g_lock);
}

static void discover_real_hwmon(void)
{
	DIR *d;
	struct dirent *de;

	pthread_mutex_lock(&g_lock);
	if (g_real_hwmon_name[0] != '\0') {
		pthread_mutex_unlock(&g_lock);
		return;
	}
	pthread_mutex_unlock(&g_lock);

	if (!real_opendir || !real_readdir || !real_closedir)
		return;

	d = real_opendir("/sys/class/drm/card1/device/hwmon");
	if (!d)
		return;

	while ((de = real_readdir(d)) != NULL) {
		if (strncmp(de->d_name, "hwmon", 5) == 0 &&
		    de->d_name[5] >= '0' && de->d_name[5] <= '9') {
			save_real_hwmon_name(de->d_name);
			break;
		}
	}
	real_closedir(d);
}

static bool rewrite_hwmon_path(const char *path, char *out, size_t out_sz)
{
	const char *marker;
	size_t prefix_len;
	const char *rest;
	char real_name[64];

	if (!g_enabled || !path)
		return false;

	if (strstr(path, "/card1/device/hwmon/hwmon0") == NULL &&
	    strstr(path, "/ae01000.display-controller/hwmon/hwmon0") == NULL)
		return false;

	marker = strstr(path, "/hwmon/hwmon0");
	if (!marker)
		return false;

	rest = marker + strlen("/hwmon/hwmon0");
	if (*rest != '\0' && *rest != '/')
		return false;

	discover_real_hwmon();

	pthread_mutex_lock(&g_lock);
	memcpy(real_name, g_real_hwmon_name, sizeof(real_name));
	pthread_mutex_unlock(&g_lock);

	if (real_name[0] == '\0' || strcmp(real_name, "hwmon0") == 0)
		return false;

	prefix_len = (size_t)(marker - path) + strlen("/hwmon/");
	if (prefix_len + strlen(real_name) + strlen(rest) + 1 > out_sz)
		return false;

	memcpy(out, path, prefix_len);
	snprintf(out + prefix_len, out_sz - prefix_len, "%s%s", real_name, rest);
	return true;
}

static bool write_all(int fd, const char *buf, size_t len)
{
	size_t off = 0;

	while (off < len) {
		ssize_t n = write(fd, buf + off, len - off);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return false;
		}
		off += (size_t)n;
	}
	return true;
}

static int make_memfd_from_parts(const char *name, int flags,
				 const char *p1, size_t l1,
				 const char *p2, size_t l2,
				 const char *p3, size_t l3)
{
	unsigned int mfd_flags = (flags & O_CLOEXEC) ? MFD_CLOEXEC : 0;
	int fd = memfd_create(name, mfd_flags);

	if (fd < 0)
		return -1;
	if ((l1 && !write_all(fd, p1, l1)) ||
	    (l2 && !write_all(fd, p2, l2)) ||
	    (l3 && !write_all(fd, p3, l3))) {
		close(fd);
		return -1;
	}
	lseek(fd, 0, SEEK_SET);
	return fd;
}

static char *read_entire_fd(int fd, size_t *out_len)
{
	size_t cap = 4096;
	size_t len = 0;
	char *buf = malloc(cap);

	if (!buf)
		return NULL;

	for (;;) {
		if (len + 4096 + 1 > cap) {
			size_t new_cap = cap * 2;
			char *nb = realloc(buf, new_cap);
			if (!nb) {
				free(buf);
				return NULL;
			}
			buf = nb;
			cap = new_cap;
		}
		ssize_t n = read(fd, buf + len, 4096);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			free(buf);
			return NULL;
		}
		if (n == 0)
			break;
		len += (size_t)n;
	}
	buf[len] = '\0';
	*out_len = len;
	return buf;
}

static int open_virtual_uevent(const char *path, int flags)
{
	int real_fd = real_open(path, O_RDONLY | O_CLOEXEC);
	size_t len = 0;
	char *data;
	int mfd;
	static const char extra[] = "PCI_ID=17CB:8300\n";

	if (real_fd < 0)
		return -1;

	data = read_entire_fd(real_fd, &len);
	close(real_fd);
	if (!data)
		return -1;

	if (strstr(data, "PCI_ID=") != NULL || strstr(data, "qcom,sm8750-dpu") == NULL) {
		free(data);
		return -1;
	}

	mfd = make_memfd_from_parts("haotian-uevent", flags,
				    data, len,
				    extra, sizeof(extra) - 1,
				    NULL, 0);
	free(data);
	return mfd;
}

static int open_virtual_pci_ids(const char *path, int flags)
{
	int real_fd = real_open(path, O_RDONLY | O_CLOEXEC);
	size_t len = 0;
	char *data;
	const char *pos;
	const char *eol;
	static const char inject[] = "\t8300  Qualcomm Adreno 830\n";
	int mfd;

	if (real_fd < 0)
		return -1;

	data = read_entire_fd(real_fd, &len);
	close(real_fd);
	if (!data)
		return -1;

	pos = strstr(data, "\n17cb  ");
	if (!pos) {
		free(data);
		return -1;
	}

	eol = strchr(pos + 1, '\n');
	if (!eol) {
		free(data);
		return -1;
	}

	size_t split = (size_t)(eol - data) + 1;
	mfd = make_memfd_from_parts("haotian-pci-ids", flags,
				    data, split,
				    inject, sizeof(inject) - 1,
				    data + split, len - split);
	free(data);
	return mfd;
}

static int maybe_open_virtual(const char *path, int flags)
{
	if (!g_enabled || !path || (flags & (O_WRONLY | O_RDWR | O_CREAT)))
		return -1;

	if (is_gpu_uevent_path(path))
		return open_virtual_uevent(path, flags);
	if (is_pci_ids_path(path))
		return open_virtual_pci_ids(path, flags);
	return -1;
}

static void track_dir(DIR *d)
{
	pthread_mutex_lock(&g_lock);
	for (int i = 0; i < MAX_TRACKED_DIRS; i++) {
		if (!g_gpu_hwmon_dirs[i]) {
			g_gpu_hwmon_dirs[i] = d;
			break;
		}
	}
	pthread_mutex_unlock(&g_lock);
}

static bool is_tracked_dir(DIR *d)
{
	bool found = false;

	pthread_mutex_lock(&g_lock);
	for (int i = 0; i < MAX_TRACKED_DIRS; i++) {
		if (g_gpu_hwmon_dirs[i] == d) {
			found = true;
			break;
		}
	}
	pthread_mutex_unlock(&g_lock);
	return found;
}

static void untrack_dir(DIR *d)
{
	pthread_mutex_lock(&g_lock);
	for (int i = 0; i < MAX_TRACKED_DIRS; i++) {
		if (g_gpu_hwmon_dirs[i] == d) {
			g_gpu_hwmon_dirs[i] = NULL;
			break;
		}
	}
	pthread_mutex_unlock(&g_lock);
}

int open(const char *path, int flags, ...)
{
	mode_t mode = 0;
	char rewritten[PATH_MAX];
	int vfd;

	resolve_syms();
	if (flags & (O_CREAT | O_TMPFILE)) {
		va_list ap;
		va_start(ap, flags);
		mode = (mode_t)va_arg(ap, int);
		va_end(ap);
	}

	vfd = maybe_open_virtual(path, flags);
	if (vfd >= 0)
		return vfd;

	if (rewrite_hwmon_path(path, rewritten, sizeof(rewritten)))
		path = rewritten;

	return real_open(path, flags, mode);
}

int open64(const char *path, int flags, ...)
{
	mode_t mode = 0;
	char rewritten[PATH_MAX];
	int vfd;

	resolve_syms();
	if (flags & (O_CREAT | O_TMPFILE)) {
		va_list ap;
		va_start(ap, flags);
		mode = (mode_t)va_arg(ap, int);
		va_end(ap);
	}

	vfd = maybe_open_virtual(path, flags);
	if (vfd >= 0)
		return vfd;

	if (rewrite_hwmon_path(path, rewritten, sizeof(rewritten)))
		path = rewritten;

	return real_open64(path, flags, mode);
}

int openat(int dirfd, const char *path, int flags, ...)
{
	mode_t mode = 0;
	char rewritten[PATH_MAX];
	int vfd;

	resolve_syms();
	if (flags & (O_CREAT | O_TMPFILE)) {
		va_list ap;
		va_start(ap, flags);
		mode = (mode_t)va_arg(ap, int);
		va_end(ap);
	}

	if (dirfd == AT_FDCWD || path[0] == '/') {
		vfd = maybe_open_virtual(path, flags);
		if (vfd >= 0)
			return vfd;
		if (rewrite_hwmon_path(path, rewritten, sizeof(rewritten)))
			path = rewritten;
	}

	return real_openat(dirfd, path, flags, mode);
}

int openat64(int dirfd, const char *path, int flags, ...)
{
	mode_t mode = 0;
	char rewritten[PATH_MAX];
	int vfd;

	resolve_syms();
	if (flags & (O_CREAT | O_TMPFILE)) {
		va_list ap;
		va_start(ap, flags);
		mode = (mode_t)va_arg(ap, int);
		va_end(ap);
	}

	if (dirfd == AT_FDCWD || path[0] == '/') {
		vfd = maybe_open_virtual(path, flags);
		if (vfd >= 0)
			return vfd;
		if (rewrite_hwmon_path(path, rewritten, sizeof(rewritten)))
			path = rewritten;
	}

	return real_openat64(dirfd, path, flags, mode);
}

DIR *opendir(const char *name)
{
	char rewritten[PATH_MAX];
	DIR *d;

	resolve_syms();
	if (rewrite_hwmon_path(name, rewritten, sizeof(rewritten)))
		name = rewritten;

	d = real_opendir(name);
	if (d && g_enabled && is_gpu_hwmon_dir_path(name))
		track_dir(d);
	return d;
}

int closedir(DIR *dirp)
{
	resolve_syms();
	if (g_enabled)
		untrack_dir(dirp);
	return real_closedir(dirp);
}

struct dirent *readdir(DIR *dirp)
{
	static __thread struct dirent fake_de;
	struct dirent *de;

	resolve_syms();
	de = real_readdir(dirp);
	if (de && g_enabled && is_tracked_dir(dirp) && is_multidigit_hwmon(de->d_name)) {
		save_real_hwmon_name(de->d_name);
		memcpy(&fake_de, de, sizeof(fake_de));
		memcpy(fake_de.d_name, "hwmon0", sizeof("hwmon0"));
		return &fake_de;
	}
	return de;
}

struct dirent64 *readdir64(DIR *dirp)
{
	static __thread struct dirent64 fake_de;
	struct dirent64 *de;

	resolve_syms();
	de = real_readdir64(dirp);
	if (de && g_enabled && is_tracked_dir(dirp) && is_multidigit_hwmon(de->d_name)) {
		save_real_hwmon_name(de->d_name);
		memcpy(&fake_de, de, sizeof(fake_de));
		memcpy(fake_de.d_name, "hwmon0", sizeof("hwmon0"));
		return &fake_de;
	}
	return de;
}

int stat(const char *path, struct stat *st)
{
	char rewritten[PATH_MAX];

	resolve_syms();
	if (rewrite_hwmon_path(path, rewritten, sizeof(rewritten)))
		path = rewritten;
	return real_stat(path, st);
}

int stat64(const char *path, struct stat64 *st)
{
	char rewritten[PATH_MAX];

	resolve_syms();
	if (rewrite_hwmon_path(path, rewritten, sizeof(rewritten)))
		path = rewritten;
	return real_stat64(path, st);
}

int lstat(const char *path, struct stat *st)
{
	char rewritten[PATH_MAX];

	resolve_syms();
	if (rewrite_hwmon_path(path, rewritten, sizeof(rewritten)))
		path = rewritten;
	return real_lstat(path, st);
}

int lstat64(const char *path, struct stat64 *st)
{
	char rewritten[PATH_MAX];

	resolve_syms();
	if (rewrite_hwmon_path(path, rewritten, sizeof(rewritten)))
		path = rewritten;
	return real_lstat64(path, st);
}

int fstatat(int dirfd, const char *path, struct stat *st, int flags)
{
	char rewritten[PATH_MAX];

	resolve_syms();
	if ((dirfd == AT_FDCWD || (path && path[0] == '/')) &&
	    rewrite_hwmon_path(path, rewritten, sizeof(rewritten)))
		path = rewritten;
	return real_fstatat(dirfd, path, st, flags);
}

int fstatat64(int dirfd, const char *path, struct stat64 *st, int flags)
{
	char rewritten[PATH_MAX];

	resolve_syms();
	if ((dirfd == AT_FDCWD || (path && path[0] == '/')) &&
	    rewrite_hwmon_path(path, rewritten, sizeof(rewritten)))
		path = rewritten;
	return real_fstatat64(dirfd, path, st, flags);
}

int statx(int dirfd, const char *path, int flags, unsigned int mask, struct statx *stx)
{
	char rewritten[PATH_MAX];

	resolve_syms();
	if ((dirfd == AT_FDCWD || (path && path[0] == '/')) &&
	    rewrite_hwmon_path(path, rewritten, sizeof(rewritten)))
		path = rewritten;
	return real_statx(dirfd, path, flags, mask, stx);
}

ssize_t readlink(const char *path, char *buf, size_t bufsiz)
{
	char rewritten[PATH_MAX];

	resolve_syms();
	if (rewrite_hwmon_path(path, rewritten, sizeof(rewritten)))
		path = rewritten;
	return real_readlink(path, buf, bufsiz);
}

ssize_t readlinkat(int dirfd, const char *path, char *buf, size_t bufsiz)
{
	char rewritten[PATH_MAX];

	resolve_syms();
	if ((dirfd == AT_FDCWD || path[0] == '/') &&
	    rewrite_hwmon_path(path, rewritten, sizeof(rewritten)))
		path = rewritten;
	return real_readlinkat(dirfd, path, buf, bufsiz);
}
