#target !windows
type dir_t = anyptr

#target darwin
pub type dirent_t = struct {
    u64 ino
    u64 off
    u16 reclen
    u16 namlen
    u8 t
    [u8;1024] name
}

#target linux
pub type dirent_t = struct {
    u64 ino
    i64 off
    u16 reclen
    u8 t
    [u8;256] name
}

#target darwin_amd64
#linkid 'opendir$INODE64'
pub fn opendir(anyptr str):dir_t

#target darwin_amd64
#linkid 'readdir$INODE64'
pub fn readdir(dir_t d):ptr<dirent_t>

#target darwin_arm64, linux
#linkid opendir
pub fn opendir(anyptr str):dir_t

#target darwin_arm64, linux
#linkid readdir
pub fn readdir(dir_t d):ptr<dirent_t>

#target !windows
#linkid closedir
pub fn closedir(dir_t d):int
