/* od-peekaboo MinGW compat: <sys/statvfs.h> over GetDiskFreeSpaceEx
 * (od-peekaboo/win32/posix.cpp). */
#ifndef PEEKABOO_SYS_STATVFS_H
#define PEEKABOO_SYS_STATVFS_H

typedef unsigned long long fsblkcnt_t;
typedef unsigned long long fsfilcnt_t;

struct statvfs {
    unsigned long f_bsize;
    unsigned long f_frsize;
    fsblkcnt_t f_blocks;
    fsblkcnt_t f_bfree;
    fsblkcnt_t f_bavail;
    fsfilcnt_t f_files;
    fsfilcnt_t f_ffree;
    fsfilcnt_t f_favail;
    unsigned long f_fsid;
    unsigned long f_flag;
    unsigned long f_namemax;
};

#ifdef __cplusplus
extern "C" {
#endif
int statvfs(const char* path, struct statvfs* buf);
#ifdef __cplusplus
}
#endif

#endif /* PEEKABOO_SYS_STATVFS_H */
