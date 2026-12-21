/* SPDX-License-Identifier: GPL-2.0-or-later */
#define syscall test_syscall
#define realpath test_realpath
#define fopen test_fopen
#define mount test_mount
#define open test_open
#define close test_close
#include "../sandbox.c"
#undef syscall
#undef realpath
#undef fopen
#undef mount
#undef open
#undef close
#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #condition); \
        exit(1); \
    } \
} while (0)

static int syscall_error;
static int mount_calls;
static unsigned long child_flags;
static const char *mountinfo;
static unsigned long root_mount_id = 1;

int test_open(const char *path, int flags, ...)
{
    (void)path;
    (void)flags;
    return 42;
}

int test_close(int fd)
{
    (void)fd;
    return 0;
}

long test_syscall(long number, ...)
{
    (void)number;
    errno = syscall_error;
    return -1;
}

char *test_realpath(const char *path, char *resolved)
{
    (void)resolved;
    if (strcmp(path, "/target") == 0)
        return strdup(path);
    errno = ENOENT;
    return NULL;
}

FILE *test_fopen(const char *path, const char *mode)
{
    FILE *file;
    CHECK(strcmp(mode, "re") == 0);
    file = tmpfile();
    CHECK(file);
    if (strcmp(path, "/proc/self/fdinfo/42") == 0)
        CHECK(fprintf(file, "mnt_id: %lu\n", root_mount_id) > 0);
    else {
        CHECK(strcmp(path, "/proc/self/mountinfo") == 0);
        CHECK(fputs(mountinfo, file) >= 0);
    }
    rewind(file);
    return file;
}

int test_mount(const char *source, const char *target, const char *filesystem,
               unsigned long flags, const void *data)
{
    (void)source;
    (void)filesystem;
    (void)data;
    mount_calls++;
    if (strcmp(target, "/target/sub") == 0)
        child_flags = flags;
    return 0;
}

int main(void)
{
    CHECK(path_in_directory("/etc", "/etc"));
    CHECK(path_in_directory("/etc/resolv.conf", "/etc"));
    CHECK(path_in_directory("/run/resolv.conf", "/run"));
    CHECK(!path_in_directory("/etc-backup/resolv.conf", "/etc"));
    CHECK(!path_in_directory("/run2/resolv.conf", "/run"));
    CHECK(!path_in_directory("/etc", "/run"));
    mountinfo = "1 0 0:1 / /target rw - tmpfs tmpfs rw\n"
                "2 1 0:2 / /target rw - tmpfs tmpfs rw\n";
    CHECK(make_mount_readonly_legacy("/target") == -1);
    CHECK(errno == EBUSY && mount_calls == 0);
    mountinfo = "1 0 0:1 / /target rw - tmpfs tmpfs rw\n"
                "2 1 0:2 / /target/sub rw,nosuid,nodev,noexec - tmpfs tmpfs rw\n";
    CHECK(make_mount_readonly_legacy("/target") == 0);
    CHECK(mount_calls == 2);
    CHECK((child_flags & (MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC)) ==
           (MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC));
    mountinfo = "1 0 0:1 / /target ro - tmpfs tmpfs rw\n"
                "2 1 0:2 / /target/sub rw - tmpfs tmpfs rw\n";
    CHECK(verify_mount_readonly("/target") == -1 && errno == EROFS);
    mountinfo = "1 0 0:1 / /target ro - tmpfs tmpfs rw\n"
                "2 1 0:2 / /target/sub ro - tmpfs tmpfs rw\n";
    CHECK(verify_mount_readonly("/target") == 0);
    /* The lower mount is hidden by the top-level sandbox bind mount. */
    mountinfo = "1 0 0:1 / /target rw - tmpfs tmpfs rw\n"
                "4 1 0:4 / /target/sub rw - tmpfs tmpfs rw\n"
                "2 1 0:2 / /target ro - tmpfs tmpfs rw\n"
                "3 2 0:3 / /target/sub ro - tmpfs tmpfs rw\n";
    root_mount_id = 2;
    CHECK(verify_mount_readonly("/target") == 0);
    mount_calls = 0;
    CHECK(make_mount_readonly_legacy("/target") == 0);
    CHECK(mount_calls == 2);
#ifdef __NR_mount_setattr
    syscall_error = EPERM;
    CHECK(make_mount_readonly_recursive("/nonexistent-sandbox-test") == -1);
    CHECK(errno == EPERM);
    syscall_error = EINVAL;
    CHECK(make_mount_readonly_recursive("/nonexistent-sandbox-test") == -1);
    CHECK(errno == EINVAL);
    syscall_error = ENOSYS;
    CHECK(make_mount_readonly_recursive("/nonexistent-sandbox-test") == -1);
    CHECK(errno == ENOENT);
#endif
    return 0;
}
