#target linux, darwin
#linkid timegm
pub fn timegm(anyptr value):i64

#target linux, darwin
#linkid atol
pub fn atol(anyptr value):i64

#target linux, darwin
#linkid strtol
pub fn strtol(anyptr value, anyptr endptr, i32 base):i64

#target linux, darwin
#linkid strtoul
pub fn strtoul(anyptr value, anyptr endptr, i32 base):u64

#target linux, darwin
#linkid localtime
pub fn localtime(anyptr timestamp):anyptr

#target linux, darwin
#linkid gmtime
pub fn gmtime(anyptr timestamp):anyptr

#target windows
#linkid _mkgmtime64
pub fn timegm(anyptr value):i64

#target windows
#linkid _atoi64
pub fn atol(anyptr value):i64

#target windows
#linkid _strtoi64
pub fn strtol(anyptr value, anyptr endptr, i32 base):i64

#target windows
#linkid _strtoui64
pub fn strtoul(anyptr value, anyptr endptr, i32 base):u64

#target windows
#linkid rt_windows_localtime
pub fn localtime(anyptr timestamp):anyptr

#target windows
#linkid rt_windows_gmtime
pub fn gmtime(anyptr timestamp):anyptr
