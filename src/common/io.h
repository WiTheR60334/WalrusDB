/* Low-level file I/O helpers shared by every layer that touches disk.
 *
 * Carried over from the banking project's store.c (pread_full, pwrite_full and
 * the "stop on a failed sync" rule), generalised so the disk manager and the
 * log manager can both use them.
 */
#ifndef WALRUS_IO_H
#define WALRUS_IO_H

#include <stddef.h>
#include <sys/types.h>

/* Return codes for wdb_pread_full. */
#define WDB_IO_OK     0
#define WDB_IO_ERR   -1 /* read/write error, errno is set */
#define WDB_IO_SHORT -2 /* hit end of file before count bytes were read */

/* Exit code used when the engine stops because durability can no longer be
 * guaranteed (a failed sync). Restarting runs recovery. */
#define WDB_EXIT_FATAL_IO 87

/* Read exactly count bytes at offset, retrying on short reads and EINTR.
 * Returns WDB_IO_OK, WDB_IO_ERR (errno set) or WDB_IO_SHORT (EOF). */
int wdb_pread_full(int fd, void *buf, size_t count, off_t offset);

/* Write exactly count bytes at offset, retrying on short writes and EINTR.
 * Returns WDB_IO_OK or WDB_IO_ERR (errno set). */
int wdb_pwrite_full(int fd, const void *buf, size_t count, off_t offset);

/* fdatasync, retrying on EINTR. Returns 0 or -1 (errno set). */
int wdb_fdatasync(int fd);

/* fsync a directory so that file creations and renames inside it are durable.
 * Returns 0 or -1 (errno set). */
int wdb_fsync_dir(const char *dir);

/* Print why the engine is stopping and _exit(WDB_EXIT_FATAL_IO).
 * After a failed fsync the kernel may have dropped the dirty pages, so retrying
 * the sync can falsely report success; the only safe move is to stop and let
 * recovery rebuild state from the log. */
_Noreturn void wdb_fatal_io(const char *what, int err);

/* fdatasync, and stop the engine if it fails. Use for every sync whose success
 * a commit or the WAL rule depends on. */
void wdb_sync_or_die(int fd, const char *what);

#endif
