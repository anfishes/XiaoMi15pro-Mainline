/*
 * haotian-android-init — Static container PID 1 wrapper for DroidLoom on Xiaomi 15 Pro (haotian)
 *
 * Runs right before /droidloom/haotian-bin/real-init (upstream droidloom-android-init):
 * 1. Patches /product/etc/build.prop in a bind-mounted copy so ro.product[.product].{manufacturer,brand}
 *    reads "Droidloom" instead of "Xiaomi" (prevents apps like KuGou from crashing in XiaoMiOaid).
 * 2. Mounts a tiny read-only tmpfs over /vendor/lib64/hw/ that preserves all original HAL modules
 *    (e.g. mapper.minigbm.so), exposes the real Turnip driver at vulkan.freedreno.real.so, and
 *    bind-mounts /droidloom/haotian-bin/libhaotian_vk_proxy.so at vulkan.freedreno.so (inside
 *    Android's sphal linker namespace) to strip illegal duplicate binary VkSemaphore waits
 *    (fixes WeChat libflutter.so Impeller deadlocks on Mesa Turnip).
 * 3. Appends hide_error_dialogs=1 / anr_show_background=0 to a bind-mounted /droidloom/ime/setup
 *    so invisible Android ANR/crash system dialogs cannot hijack IME focus in per-task Wayland mode.
 */

#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

static void write_all(int fd, const char *buf, size_t len) {
    while (len > 0) {
        ssize_t n = write(fd, buf, len);
        if (n <= 0) break;
        buf += n;
        len -= (size_t)n;
    }
}

static bool touch_file(const char *path, mode_t mode) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0) return false;
    close(fd);
    (void)chmod(path, mode);
    return true;
}

static void replace_lines(const char *in, size_t len, int out_fd) {
    const char *p = in, *end = in + len;
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        size_t llen = nl ? (size_t)(nl - p + 1) : (size_t)(end - p);
        size_t clen = (llen > 0 && p[llen - 1] == '\n') ? llen - 1 : llen;
        if (clen == 30 && memcmp(p, "ro.product.manufacturer=Xiaomi", 30) == 0) {
            const char *r = "ro.product.manufacturer=Droidloom\n";
            write_all(out_fd, r, strlen(r));
        } else if (clen == 38 && memcmp(p, "ro.product.product.manufacturer=Xiaomi", 38) == 0) {
            const char *r = "ro.product.product.manufacturer=Droidloom\n";
            write_all(out_fd, r, strlen(r));
        } else if (clen == 23 && memcmp(p, "ro.product.brand=Xiaomi", 23) == 0) {
            const char *r = "ro.product.brand=Droidloom\n";
            write_all(out_fd, r, strlen(r));
        } else if (clen == 31 && memcmp(p, "ro.product.product.brand=Xiaomi", 31) == 0) {
            const char *r = "ro.product.product.brand=Droidloom\n";
            write_all(out_fd, r, strlen(r));
        } else {
            write_all(out_fd, p, llen);
        }
        p += llen;
    }
}

static void setup_product_build_prop(void) {
    int fd = open("/product/etc/build.prop", O_RDONLY);
    if (fd < 0) return;
    struct stat st;
    if (fstat(fd, &st) == 0 && st.st_size > 0 && st.st_size < 1024 * 1024) {
        char *buf = malloc((size_t)st.st_size + 1);
        if (buf) {
            ssize_t n = read(fd, buf, (size_t)st.st_size);
            if (n > 0) {
                buf[n] = '\0';
                if (strstr(buf, "=Xiaomi") != NULL) {
                    const char *tmp = "/dev/.haotian_product_build.prop";
                    int ofd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
                    if (ofd >= 0) {
                        replace_lines(buf, (size_t)n, ofd);
                        close(ofd);
                        (void)chmod(tmp, 0644);
                        (void)mount(tmp, "/product/etc/build.prop", NULL, MS_BIND, NULL);
                    }
                }
            }
            free(buf);
        }
    }
    close(fd);
}

static void setup_vulkan_proxy(void) {
    const char *hw_dir = "/vendor/lib64/hw";
    const char *orig_vk = "/vendor/lib64/hw/vulkan.freedreno.so";
    const char *real_vk = "/vendor/lib64/hw/vulkan.freedreno.real.so";
    const char *proxy_so = "/droidloom/haotian-bin/libhaotian_vk_proxy.so";
    const char *orig_save = "/dev/.haotian_hw_orig";

    /* Idempotent across multi-stage Android init re-execs */
    if (access(real_vk, F_OK) == 0) {
        return;
    }
    if (access(orig_vk, R_OK) != 0 || access(proxy_so, R_OK) != 0) {
        return;
    }

    (void)mkdir(orig_save, 0755);
    if (mount(hw_dir, orig_save, NULL, MS_BIND, NULL) != 0) {
        (void)rmdir(orig_save);
        return;
    }

    if (mount("tmpfs", hw_dir, "tmpfs", MS_NOSUID | MS_NODEV, "mode=0755,size=1m") != 0) {
        (void)umount2(orig_save, MNT_DETACH);
        (void)rmdir(orig_save);
        return;
    }

    bool ok = false;
    DIR *dir = opendir(orig_save);
    if (dir) {
        bool bound_real = false;
        bool bound_proxy = false;
        bool other_failed = false;
        struct dirent *ent;
        while ((ent = readdir(dir)) != NULL) {
            const char *name = ent->d_name;
            if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;

            char src_path[PATH_MAX];
            char dst_path[PATH_MAX];
            if (snprintf(src_path, sizeof(src_path), "%s/%s", orig_save, name) >= (int)sizeof(src_path)) {
                continue;
            }

            struct stat st;
            if (lstat(src_path, &st) != 0) continue;

            if (strcmp(name, "vulkan.freedreno.so") == 0 && S_ISREG(st.st_mode)) {
                const char *real_dst = "/vendor/lib64/hw/vulkan.freedreno.real.so";
                const char *vk_dst = "/vendor/lib64/hw/vulkan.freedreno.so";
                if (touch_file(real_dst, 0644) &&
                    mount(src_path, real_dst, NULL, MS_BIND, NULL) == 0) {
                    bound_real = true;
                }
                if (touch_file(vk_dst, 0644) &&
                    mount(proxy_so, vk_dst, NULL, MS_BIND, NULL) == 0) {
                    bound_proxy = true;
                }
            } else if (S_ISREG(st.st_mode)) {
                if (snprintf(dst_path, sizeof(dst_path), "%s/%s", hw_dir, name) < (int)sizeof(dst_path)) {
                    if (!touch_file(dst_path, st.st_mode & 0777) ||
                        mount(src_path, dst_path, NULL, MS_BIND, NULL) != 0) {
                        other_failed = true;
                    }
                }
            } else if (S_ISLNK(st.st_mode)) {
                char link_target[PATH_MAX];
                ssize_t lsz = readlink(src_path, link_target, sizeof(link_target) - 1);
                if (lsz > 0) {
                    link_target[lsz] = '\0';
                    if (snprintf(dst_path, sizeof(dst_path), "%s/%s", hw_dir, name) < (int)sizeof(dst_path)) {
                        (void)symlink(link_target, dst_path);
                    }
                }
            }
        }
        closedir(dir);
        ok = bound_real && bound_proxy && !other_failed;
    }

    if (ok) {
        (void)mount(NULL, hw_dir, NULL, MS_REMOUNT | MS_RDONLY | MS_NOSUID | MS_NODEV, NULL);
    } else {
        /* Roll back cleanly to stock /vendor/lib64/hw if anything went wrong */
        (void)umount2(hw_dir, MNT_DETACH);
    }

    (void)umount2(orig_save, MNT_DETACH);
    (void)rmdir(orig_save);
}

static void setup_ime_setup_hook(void) {
    const char *orig = "/droidloom/ime/setup";
    const char *tmp = "/dev/.haotian_ime_setup";
    const char *extra =
        "\n# Haotian: keep invisible Android ANR/crash dialogs from hijacking IME focus\n"
        "cmd settings put global hide_error_dialogs 1 || true\n"
        "cmd settings put secure anr_show_background 0 || true\n";

    int fd = open(orig, O_RDONLY);
    if (fd < 0) return;
    struct stat st;
    if (fstat(fd, &st) == 0 && st.st_size > 0 && st.st_size < 65536) {
        char *buf = malloc((size_t)st.st_size + 1);
        if (buf) {
            ssize_t n = read(fd, buf, (size_t)st.st_size);
            if (n > 0) {
                buf[n] = '\0';
                if (strstr(buf, "hide_error_dialogs") == NULL) {
                    int ofd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0755);
                    if (ofd >= 0) {
                        write_all(ofd, buf, (size_t)n);
                        write_all(ofd, extra, strlen(extra));
                        close(ofd);
                        (void)chmod(tmp, 0755);
                        (void)mount(tmp, orig, NULL, MS_BIND, NULL);
                    }
                }
            }
            free(buf);
        }
    }
    close(fd);
}

int main(int argc, char **argv) {
    (void)argc;
    setup_product_build_prop();
    setup_vulkan_proxy();
    setup_ime_setup_hook();
    execv("/droidloom/haotian-bin/real-init", argv);
    _exit(127);
}
