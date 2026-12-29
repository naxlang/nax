#!target windows
mod libc

pub const AF_INET6 = 23

// stdio.h constants
pub const _IOLBF = 64
pub const _IONBF = 4
pub const BUFSIZ = 512
pub const FILENAME_MAX = 260
pub const FOPEN_MAX = 20
pub const TMP_MAX = 2147483647
pub const L_tmpnam = 260

// Time constants
pub const CLOCKS_PER_SEC = 1000

// Clock types
pub const CLOCK_MONOTONIC = 1
pub const CLOCK_PROCESS_CPUTIME_ID = 2
pub const CLOCK_THREAD_CPUTIME_ID = 3
pub const CLOCK_REALTIME_COARSE = 4

// Timer constants
pub const TIMER_ABSTIME = 1

// File access modes
pub const O_ACCMODE = 0o3

// File creation flags
pub const O_CREAT = 0x100
pub const O_EXCL = 0x400
pub const O_TRUNC = 0x200

// File status flags
pub const O_APPEND = 0x8
