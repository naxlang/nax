#!target darwin
mod libc

pub const AF_INET6 = 30

// stdio.h constants
pub const _IOLBF = 1
pub const _IONBF = 2
pub const BUFSIZ = 1024
pub const FILENAME_MAX = 1024
pub const FOPEN_MAX = 20
pub const TMP_MAX = 308915776
pub const L_tmpnam = 1024
pub const L_ctermid = 1024

// Time constants
pub const CLOCKS_PER_SEC = 1000000

// Clock types
pub const CLOCK_MONOTONIC = 6
pub const CLOCK_PROCESS_CPUTIME_ID = 12
pub const CLOCK_THREAD_CPUTIME_ID = 16
pub const CLOCK_MONOTONIC_RAW = 4

// File lock structure
pub type flock = struct {
    off_t l_start
    off_t l_len
    pid_t l_pid
    i16 l_type
    i16 l_whence
}

// File access modes
pub const O_ACCMODE = 0o3
pub const O_SEARCH = 0x40100000
pub const O_EXEC = 0x40000000

// File creation flags
pub const O_CREAT = 0x200
pub const O_EXCL = 0x800
pub const O_NOCTTY = 0x20000
pub const O_TRUNC = 0x400

// File status flags
pub const O_APPEND = 0x8
pub const O_ASYNC = 0x40
pub const O_DSYNC = 0x400000
pub const O_NONBLOCK = 0x4
pub const O_NDELAY = 0x4
pub const O_SYNC = 0x80

// fcntl commands
pub const F_DUPFD = 0
pub const F_GETFD = 1
pub const F_SETFD = 2
pub const F_GETFL = 3
pub const F_SETFL = 4
pub const F_GETLK = 7
pub const F_SETLK = 8
pub const F_SETLKW = 9
pub const F_GETOWN = 5
pub const F_SETOWN = 6

// OFD locks
pub const F_OFD_GETLK = 92
pub const F_OFD_SETLK = 90
pub const F_OFD_SETLKW = 91

// Additional fcntl commands
pub const F_DUPFD_CLOEXEC = 67

// Lock types
pub const F_RDLCK = 1
pub const F_WRLCK = 3
pub const F_UNLCK = 2

// File descriptor flags
pub const FD_CLOEXEC = 1

// AT constants
pub const AT_FDCWD = -2
pub const AT_SYMLINK_NOFOLLOW = 0x20
pub const AT_REMOVEDIR = 0x80
pub const AT_SYMLINK_FOLLOW = 0x40
pub const AT_EACCESS = 0x10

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
pub const F_SETLEASE = 106
pub const F_GETLEASE = 107

/*
 * Protections are chosen from these bits, or-ed together
 */
pub const PROT_NONE = 0x00
pub const PROT_READ = 0x01
pub const PROT_WRITE = 0x02
pub const PROT_EXEC = 0x04

pub const MAP_ANON = 0x1000
pub const MAP_COPY = 0x2
pub const MAP_FILE = 0x0
pub const MAP_FIXED = 0x10
pub const MAP_HASSEMAPHORE = 0x200
pub const MAP_JIT = 0x800
pub const MAP_NOCACHE = 0x400
pub const MAP_NOEXTEND = 0x100
pub const MAP_NORESERVE = 0x40
pub const MAP_PRIVATE = 0x2
pub const MAP_RENAME = 0x20
