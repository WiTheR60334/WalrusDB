#include "io.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int wdb_pread_full(int fd, void *buf, size_t count, off_t offset) {
    size_t done = 0;
    while (done < count) {
        ssize_t n = pread(fd, (char *)buf + done, count - done, offset + (off_t)done);
        if (n < 0) {
            if (errno == EINTR) continue;
            return WDB_IO_ERR;
        }
        if (n == 0) return WDB_IO_SHORT;
        done += (size_t)n;
    }
    return WDB_IO_OK;
}

int wdb_pwrite_full(int fd, const void *buf, size_t count, off_t offset) {
    size_t done = 0;
    while (done < count) {
        ssize_t n = pwrite(fd, (const char *)buf + done, count - done, offset + (off_t)done);
        if (n < 0) {
            if (errno == EINTR) continue;
            return WDB_IO_ERR;
        }
        if (n == 0) {
            errno = EIO;
            return WDB_IO_ERR;
        }
        done += (size_t)n;
    }
    return WDB_IO_OK;
}

int wdb_fdatasync(int fd) {
    while (fdatasync(fd) != 0) {
        if (errno == EINTR) continue;
        return -1;
    }
    return 0;
}

int wdb_fsync_dir(const char *dir) {
    int fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return -1;
    int rc = 0;
    while (fsync(fd) != 0) {
        if (errno == EINTR) continue;
        rc = -1;
        break;
    }
    int saved = errno;
    close(fd);
    errno = saved;
    return rc;
}

_Noreturn void wdb_fatal_io(const char *what, int err) {
    dprintf(STDERR_FILENO,
            "walrusdb FATAL: %s failed: %s. Durability can no longer be guaranteed; "
            "the engine is stopping. Reopen the database to run recovery.\n",
            what ? what : "storage operation", strerror(err));
    _exit(WDB_EXIT_FATAL_IO);
}

void wdb_sync_or_die(int fd, const char *what) {
    if (wdb_fdatasync(fd) != 0) wdb_fatal_io(what, errno);
}
