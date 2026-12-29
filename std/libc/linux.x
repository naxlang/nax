#!target linux
mod libc

pub const AF_INET6 = 10

// stdio.h constants
pub const _IOLBF = 1
pub const _IONBF = 2
pub const BUFSIZ = 1024
pub const FILENAME_MAX = 4096
pub const FOPEN_MAX = 1000
pub const TMP_MAX = 10000
pub const L_tmpnam = 20
pub const L_ctermid = 20
pub const L_cuserid = 20

// Time constants
pub const CLOCKS_PER_SEC = 1000000

// Clock types
pub const CLOCK_MONOTONIC = 1
pub const CLOCK_PROCESS_CPUTIME_ID = 2
pub const CLOCK_THREAD_CPUTIME_ID = 3
pub const CLOCK_MONOTONIC_RAW = 4
pub const CLOCK_REALTIME_COARSE = 5
pub const CLOCK_MONOTONIC_COARSE = 6
pub const CLOCK_BOOTTIME = 7
pub const CLOCK_REALTIME_ALARM = 8
pub const CLOCK_BOOTTIME_ALARM = 9
pub const CLOCK_SGI_CYCLE = 10
pub const CLOCK_TAI = 11

// Timer constants
pub const TIMER_ABSTIME = 1

// File lock structure
pub type flock = struct {
    i16 l_type
    i16 l_whence
    off_t l_start
    off_t l_len
    pid_t l_pid
}

// File access modes
pub const O_ACCMODE = 0o3
pub const O_SEARCH = 0o10000000
pub const O_EXEC = 0o10000000
pub const O_PATH = 0o10000000
pub const O_TTY_INIT = 0

// File creation flags
pub const O_CREAT = 0o100
pub const O_EXCL = 0o200
pub const O_NOCTTY = 0o400
pub const O_TRUNC = 0o1000

// File status flags
pub const O_APPEND = 0o2000
pub const O_ASYNC = 0o20000
pub const O_DSYNC = 0o10000
pub const O_NONBLOCK = 0o4000
pub const O_NDELAY = 0o4000
pub const O_SYNC = 0o4010000

// fcntl commands
pub const F_DUPFD = 0
pub const F_GETFD = 1
pub const F_SETFD = 2
pub const F_GETFL = 3
pub const F_SETFL = 4
pub const F_GETLK = 5
pub const F_SETLK = 6
pub const F_SETLKW = 7
pub const F_GETOWN = 9
pub const F_SETOWN = 8

// OFD locks
pub const F_OFD_GETLK = 36
pub const F_OFD_SETLK = 37
pub const F_OFD_SETLKW = 38

// Additional fcntl commands
pub const F_DUPFD_CLOEXEC = 1030

// Lock types
pub const F_RDLCK = 0
pub const F_WRLCK = 1
pub const F_UNLCK = 2

// File descriptor flags
pub const FD_CLOEXEC = 1

// AT constants
pub const AT_FDCWD = -100
pub const AT_SYMLINK_NOFOLLOW = 0x100
pub const AT_REMOVEDIR = 0x200
pub const AT_SYMLINK_FOLLOW = 0x400
pub const AT_EACCESS = 0x200
pub const AT_NO_AUTOMOUNT = 0x800
pub const AT_EMPTY_PATH = 0x1000
pub const AT_STATX_SYNC_TYPE = 0x6000
pub const AT_STATX_SYNC_AS_STAT = 0x0000
pub const AT_STATX_FORCE_SYNC = 0x2000
pub const AT_STATX_DONT_SYNC = 0x4000
pub const AT_RECURSIVE = 0x8000

// POSIX advisory information constants
pub const POSIX_FADV_NORMAL = 0
pub const POSIX_FADV_RANDOM = 1
pub const POSIX_FADV_SEQUENTIAL = 2
pub const POSIX_FADV_WILLNEED = 3
pub const POSIX_FADV_DONTNEED = 4
pub const POSIX_FADV_NOREUSE = 5

// File mode constants
pub const S_ISUID = 0o4000
pub const S_ISGID = 0o2000
pub const S_ISVTX = 0o1000

// File locking constants
pub const F_ULOCK = 0
pub const F_LOCK = 1
pub const F_TLOCK = 2
pub const F_TEST = 3

// Additional fcntl commands (GNU/Linux extensions)
pub const F_SETLEASE = 1024
pub const F_GETLEASE = 1025
pub const F_NOTIFY = 1026
pub const F_CANCELLK = 1029
pub const F_SETPIPE_SZ = 1031
pub const F_GETPIPE_SZ = 1032
pub const F_ADD_SEALS = 1033
pub const F_GET_SEALS = 1034

// File sealing constants
pub const F_SEAL_SEAL = 0x0001
pub const F_SEAL_SHRINK = 0x0002
pub const F_SEAL_GROW = 0x0004
pub const F_SEAL_WRITE = 0x0008
pub const F_SEAL_FUTURE_WRITE = 0x0010

// Read/write hint constants
pub const F_GET_RW_HINT = 1035
pub const F_SET_RW_HINT = 1036
pub const F_GET_FILE_RW_HINT = 1037
pub const F_SET_FILE_RW_HINT = 1038

pub const RWF_WRITE_LIFE_NOT_SET = 0
pub const RWH_WRITE_LIFE_NONE = 1
pub const RWH_WRITE_LIFE_SHORT = 2
pub const RWH_WRITE_LIFE_MEDIUM = 3
pub const RWH_WRITE_LIFE_LONG = 4
pub const RWH_WRITE_LIFE_EXTREME = 5

// Directory notification constants
pub const DN_ACCESS = 0x00000001
pub const DN_MODIFY = 0x00000002
pub const DN_CREATE = 0x00000004
pub const DN_DELETE = 0x00000008
pub const DN_RENAME = 0x00000010
pub const DN_ATTRIB = 0x00000020
pub const DN_MULTISHOT = 0x80000000

// File owner types
pub const F_OWNER_TID = 0
pub const F_OWNER_PID = 1
pub const F_OWNER_PGRP = 2
pub const F_OWNER_GID = 2

// Fallocate flags
pub const FALLOC_FL_KEEP_SIZE = 1
pub const FALLOC_FL_PUNCH_HOLE = 2
pub const MAX_HANDLE_SZ = 128

// Sync file range flags
pub const SYNC_FILE_RANGE_WAIT_BEFORE = 1
pub const SYNC_FILE_RANGE_WRITE = 2
pub const SYNC_FILE_RANGE_WAIT_AFTER = 4

// Splice flags
pub const SPLICE_F_MOVE = 1
pub const SPLICE_F_NONBLOCK = 2
pub const SPLICE_F_MORE = 4
pub const SPLICE_F_GIFT = 8

/*
 * Protections are chosen from these bits, or-ed together
 */
pub const PROT_NONE = 0x00
pub const PROT_READ = 0x01
pub const PROT_WRITE = 0x02
pub const PROT_EXEC = 0x04

pub const MAP_ANON = 0x20
pub const MAP_FILE = 0x0
pub const MAP_FIXED = 0x10
pub const MAP_NORESERVE = 0x4000
pub const MAP_PRIVATE = 0x2
