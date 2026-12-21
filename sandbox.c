/* SPDX-License-Identifier: GPL-2.0-or-later */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <mntent.h>
#include <sched.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <sys/prctl.h>
#include <sys/mount.h>
#include <sys/syscall.h>
#include <sys/capability.h>
#include <sys/stat.h>

#include <glib.h>

#ifndef MS_NOSYMFOLLOW
#define MS_NOSYMFOLLOW 256
#endif
#ifndef AT_RECURSIVE
#define AT_RECURSIVE 0x8000
#endif
#ifndef MOUNT_ATTR_RDONLY
#define MOUNT_ATTR_RDONLY 0x00000001ULL
#endif

static int path_in_directory(const char *path, const char *directory)
{
    size_t len = strlen(directory);
    return strncmp(path, directory, len) == 0 &&
           (path[len] == '\0' || path[len] == '/');
}

struct sandbox_mount {
    char *path;
    unsigned long flags;
    unsigned long id;
    unsigned long parent;
    bool readonly;
};

static int mount_id_for_path(const char *path, unsigned long *id)
{
    char name[64], line[128];
    int fd = open(path, O_PATH | O_CLOEXEC), ret = -1, saved_errno;
    FILE *info;

    if (fd < 0)
        return -1;
    snprintf(name, sizeof(name), "/proc/self/fdinfo/%d", fd);
    info = fopen(name, "re");
    if (!info)
        goto out;
    while (fgets(line, sizeof(line), info)) {
        if (sscanf(line, "mnt_id: %lu", id) == 1) {
            ret = 0;
            break;
        }
    }
    if (ret < 0)
        errno = EIO;
    saved_errno = errno;
    fclose(info);
    errno = saved_errno;
out:
    saved_errno = errno;
    close(fd);
    errno = saved_errno;
    return ret;
}

static void free_sandbox_mount(gpointer data)
{
    struct sandbox_mount *mount = data;
    g_free(mount->path);
    g_free(mount);
}

static bool mount_in_tree(GHashTable *by_id, struct sandbox_mount *entry,
                          unsigned long root_id)
{
    guint depth, count = g_hash_table_size(by_id);
    for (depth = 0; entry && depth < count; depth++) {
        if (entry->id == root_id)
            return true;
        if (entry->id == entry->parent)
            break;
        entry = g_hash_table_lookup(by_id, GSIZE_TO_POINTER(entry->parent));
    }
    return false;
}

/* Read and validate the entire private mount tree before modifying it. */
static GPtrArray *read_mount_tree(const char *path, bool readonly)
{
    static const struct {
        const char *name;
        unsigned long flag;
    } options[] = {
        { "nosuid", MS_NOSUID },           { "nodev", MS_NODEV },
        { "noexec", MS_NOEXEC },           { "noatime", MS_NOATIME },
        { "nodiratime", MS_NODIRATIME },   { "relatime", MS_RELATIME },
        { "strictatime", MS_STRICTATIME }, { "nosymfollow", MS_NOSYMFOLLOW },
    };
    char *root = realpath(path, NULL), *line = NULL;
    size_t line_len = 0;
    FILE *mountinfo;
    GHashTable *seen, *by_id;
    GPtrArray *mounts, *tree;
    unsigned long root_id;
    int saved_errno, found_root = 0;

    if (!root)
        return NULL;
    if (mount_id_for_path(root, &root_id) < 0) {
        free(root);
        return NULL;
    }
    mounts = g_ptr_array_new_with_free_func(free_sandbox_mount);
    tree = g_ptr_array_new_with_free_func(free_sandbox_mount);
    seen = g_hash_table_new(g_str_hash, g_str_equal);
    by_id = g_hash_table_new(g_direct_hash, g_direct_equal);
    mountinfo = fopen("/proc/self/mountinfo", "re");
    if (!mountinfo)
        goto out;
    while (getline(&line, &line_len, mountinfo) >= 0) {
        char **fields = g_strsplit(line, " ", 7);
        char *mountpoint;
        struct sandbox_mount *mount;
        struct mntent entry = { 0 };
        unsigned long flags = MS_REMOUNT | MS_BIND | MS_RDONLY;
        size_t i;

        if (g_strv_length(fields) < 6) {
            g_strfreev(fields);
            errno = EINVAL;
            goto out;
        }
        mountpoint = g_strcompress(fields[4]);
        entry.mnt_opts = fields[5];
        for (i = 0; i < sizeof(options) / sizeof(options[0]); i++)
            if (hasmntopt(&entry, options[i].name))
                flags |= options[i].flag;
        mount = g_new0(struct sandbox_mount, 1);
        if (sscanf(fields[0], "%lu", &mount->id) != 1 ||
            sscanf(fields[1], "%lu", &mount->parent) != 1) {
            g_free(mountpoint);
            g_free(mount);
            g_strfreev(fields);
            errno = EINVAL;
            goto out;
        }
        mount->path = mountpoint;
        mount->flags = flags;
        mount->readonly = hasmntopt(&entry, "ro") != NULL;
        if (g_hash_table_contains(by_id, GSIZE_TO_POINTER(mount->id))) {
            free_sandbox_mount(mount);
            g_strfreev(fields);
            errno = EINVAL;
            goto out;
        }
        g_ptr_array_add(mounts, mount);
        g_hash_table_insert(by_id, GSIZE_TO_POINTER(mount->id), mount);
        g_strfreev(fields);
    }
    if (!feof(mountinfo)) {
        if (!errno)
            errno = EIO;
        goto out;
    }
    for (guint i = 0; i < mounts->len; i++) {
        struct sandbox_mount *mount = g_ptr_array_index(mounts, i), *copy;
        if (!mount_in_tree(by_id, mount, root_id))
            continue;
        if (mount->id == root_id && strcmp(mount->path, root) == 0)
            found_root = 1;
        if (!readonly && g_hash_table_contains(seen, mount->path)) {
            errno = EBUSY;
            goto out;
        }
        if (readonly && !mount->readonly) {
            errno = EROFS;
            goto out;
        }
        copy = g_new(struct sandbox_mount, 1);
        *copy = *mount;
        copy->path = g_strdup(mount->path);
        g_ptr_array_add(tree, copy);
        g_hash_table_add(seen, copy->path);
    }
    if (!found_root) {
        errno = EINVAL;
        goto out;
    }
    saved_errno = 0;
    goto finish;
out:
    saved_errno = errno;
finish:
    if (mountinfo)
        fclose(mountinfo);
    free(line);
    free(root);
    g_hash_table_destroy(seen);
    g_hash_table_destroy(by_id);
    g_ptr_array_free(mounts, TRUE);
    if (saved_errno) {
        g_ptr_array_free(tree, TRUE);
        tree = NULL;
    }
    errno = saved_errno;
    return tree;
}

static int make_mount_readonly_legacy(const char *path)
{
    GPtrArray *mounts = read_mount_tree(path, false);
    guint i;
    int ret = -1, saved_errno;

    if (!mounts)
        return -1;
    for (i = 0; i < mounts->len; i++) {
        struct sandbox_mount *mountpoint = g_ptr_array_index(mounts, i);
        if (mount(NULL, mountpoint->path, NULL, mountpoint->flags, NULL) < 0)
            goto out;
    }
    ret = 0;
out:
    saved_errno = errno;
    g_ptr_array_free(mounts, TRUE);
    errno = saved_errno;
    return ret;
}

static int verify_mount_readonly(const char *path)
{
    GPtrArray *mounts = read_mount_tree(path, true);
    if (!mounts)
        return -1;
    g_ptr_array_free(mounts, TRUE);
    return 0;
}

/* mount_setattr(2) changes the whole bind mount tree in one operation.
 * Define the ABI locally for builds with older kernel headers. */
struct sandbox_mount_attr {
    uint64_t attr_set;
    uint64_t attr_clr;
    uint64_t propagation;
    uint64_t userns_fd;
};

static int make_mount_readonly_recursive(const char *path)
{
#ifdef __NR_mount_setattr
    struct sandbox_mount_attr attr = { .attr_set = MOUNT_ATTR_RDONLY };
    if (syscall(__NR_mount_setattr, AT_FDCWD, path, AT_RECURSIVE, &attr,
                sizeof(attr)) == 0)
        return 0;
    if (errno != ENOSYS) {
        if (errno == EPERM) {
            fprintf(stderr,
                    "mount_setattr denied (check permissions or seccomp)\n");
            errno = EPERM;
        }
        return -1;
    }
#endif
    return make_mount_readonly_legacy(path);
}

static int add_mount(const char *from, const char *to)
{
    int ret;

    ret = mount("", from, "", MS_SLAVE | MS_REC, NULL);
    if (ret < 0 && errno != EINVAL) {
        fprintf(stderr, "cannot make mount propagation slave %s\n", from);
        return ret;
    }
    ret = mount(from, to, "",
                MS_BIND | MS_REC | MS_SLAVE | MS_NOSUID | MS_NODEV | MS_NOEXEC,
                NULL);
    if (ret < 0) {
        fprintf(stderr, "cannot bind mount %s to %s (errno: %d)\n", from, to,
                errno);
        return ret;
    }
    ret = mount("", to, "", MS_SLAVE | MS_REC, NULL);
    if (ret < 0) {
        fprintf(stderr, "cannot make mount propagation slave %s\n", to);
        return ret;
    }
    ret = make_mount_readonly_recursive(to);
    if (ret < 0) {
        fprintf(stderr, "cannot recursively remount ro %s: %s\n", to,
                strerror(errno));
        return ret;
    }
    ret = mount(from, to, "",
                MS_REMOUNT | MS_BIND | MS_RDONLY | MS_NOSUID | MS_NODEV |
                    MS_NOEXEC,
                NULL);
    if (ret < 0) {
        fprintf(stderr, "cannot remount ro %s\n", to);
        return ret;
    }
    ret = verify_mount_readonly(to);
    if (ret < 0) {
        fprintf(stderr, "cannot verify read-only mounts under %s: %s\n", to,
                strerror(errno));
        return ret;
    }
    return 0;
}

/* Bind /etc/resolv.conf if it is a symlink to a file outside /etc or
 * /run. */
static int bind_escaped_resolv_conf(const char *root)
{
    char *real_resolv = realpath("/etc/resolv.conf", NULL);

    /* Doesn't exist or is not an escaping symlink */
    if (real_resolv == NULL || path_in_directory(real_resolv, "/etc") ||
        path_in_directory(real_resolv, "/run")) {
        free(real_resolv);
        return 0;
    }

    char *resolv_dest = g_strconcat(root, real_resolv, NULL);
    char *resolv_dest_dir = g_path_get_dirname(resolv_dest);
    int ret = 0;

    fprintf(stderr,
            "sandbox: /etc/resolv.conf (-> %s) seems a symlink to a file "
            "outside {/etc, /run}, attempting to bind it as well.\n",
            real_resolv);

    ret = g_mkdir_with_parents(resolv_dest_dir, 0755);
    if (ret < 0) {
        fprintf(stderr, "cannot create resolve dest dir path: %s\n",
                resolv_dest_dir);
        goto finish;
    }

    ret = creat(resolv_dest, 0644);
    if (ret < 0) {
        fprintf(stderr, "cannot create empty resolv.conf dest file %s\n",
                resolv_dest);
        goto finish;
    }
    close(ret);

    ret = add_mount(real_resolv, resolv_dest);
    if (ret < 0) {
        fprintf(stderr, "cannot bind mount resolv.conf\n");
    }

finish:

    free(real_resolv);
    g_free(resolv_dest);
    g_free(resolv_dest_dir);
    return ret;
}

/* lock down the process doing the following:
 - create a new mount namespace
 - bind mount /etc and /run from the host
 - pivot_root in the new tmpfs.
 - drop all capabilities.
*/
int create_sandbox()
{
    int ret, i;
    struct __user_cap_header_struct hdr = { _LINUX_CAPABILITY_VERSION_3, 0 };
    struct __user_cap_data_struct data[2] = { { 0 } };

    ret = unshare(CLONE_NEWNS);
    if (ret < 0) {
        fprintf(stderr, "cannot unshare new mount namespace\n");
        return ret;
    }
    ret = mount("", "/", "", MS_PRIVATE | MS_REC, NULL);
    if (ret < 0) {
        fprintf(stderr, "cannot remount / private\n");
        return ret;
    }

    ret = mount("tmpfs", "/tmp", "tmpfs", MS_NOSUID | MS_NODEV | MS_NOEXEC,
                "size=1k");
    if (ret < 0) {
        fprintf(stderr, "cannot mount tmpfs on /tmp\n");
        return ret;
    }

    ret = mkdir("/tmp/etc", 0755);
    if (ret < 0) {
        fprintf(stderr, "cannot mkdir /etc\n");
        return ret;
    }

    ret = mkdir("/tmp/old", 0755);
    if (ret < 0) {
        fprintf(stderr, "cannot mkdir /old\n");
        return ret;
    }

    ret = mkdir("/tmp/run", 0755);
    if (ret < 0) {
        fprintf(stderr, "cannot mkdir /run\n");
        return ret;
    }

    ret = add_mount("/etc", "/tmp/etc");
    if (ret < 0) {
        return ret;
    }

    ret = bind_escaped_resolv_conf("/tmp");
    if (ret < 0) {
        return ret;
    }

    ret = add_mount("/run", "/tmp/run");
    if (ret < 0) {
        return ret;
    }

    ret = chdir("/tmp");
    if (ret < 0) {
        fprintf(stderr, "cannot chdir to /tmp\n");
        return ret;
    }

    ret = syscall(__NR_pivot_root, ".", "old");
    if (ret < 0) {
        fprintf(stderr, "cannot pivot_root to /tmp\n");
        return ret;
    }

    ret = chdir("/");
    if (ret < 0) {
        fprintf(stderr, "cannot chdir to /\n");
        return ret;
    }

    ret = umount2("/old", MNT_DETACH);
    if (ret < 0) {
        fprintf(stderr, "cannot umount /old\n");
        return ret;
    }

    ret = rmdir("/old");
    if (ret < 0) {
        fprintf(stderr, "cannot rmdir /old\n");
        return ret;
    }

    ret = mount("tmpfs", "/", "tmpfs", MS_REMOUNT | MS_RDONLY, "size=0k");
    if (ret < 0) {
        fprintf(stderr, "cannot remount / as read-only\n");
        /* error is negligible (#163) */
    }

    ret = prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    if (ret < 0) {
        fprintf(stderr, "prctl(PR_SET_NO_NEW_PRIVS)\n");
        return ret;
    }

    ret = prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_CLEAR_ALL, 0, 0, 0);
    if (ret < 0) {
        fprintf(stderr, "prctl(PR_CAP_AMBIENT_CLEAR_ALL)\n");
        return ret;
    }
    for (i = 0;; i++) {
        if (i == CAP_NET_BIND_SERVICE)
            continue;
        ret = prctl(PR_CAPBSET_DROP, i, 0, 0, 0);
        if (ret < 0) {
            if (errno == EINVAL)
                break;
            fprintf(stderr, "prctl(PR_CAPBSET_DROP)\n");
            return ret;
        }
    }

    memset(&data, 0, sizeof(data));
    data[0].effective |= 1 << CAP_NET_BIND_SERVICE;
    data[0].permitted |= 1 << CAP_NET_BIND_SERVICE;
    data[0].inheritable |= 1 << CAP_NET_BIND_SERVICE;
    ret = capset(&hdr, data);
    if (ret < 0) {
        fprintf(stderr, "capset(0)\n");
        return ret;
    }

    return 0;
}
