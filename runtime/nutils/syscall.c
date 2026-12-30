#include "syscall.h"

#ifdef __WINDOWS
#include <process.h>
#else
#include <arpa/inet.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "errno.h"
#include "fcntl.h"
#include "nutils.h"
#include "runtime/processor.h"
#include "string.h"
#include "vec.h"

// 基于 execve 进行改造
/**
 * n_list_t 中的元素是 string_t
 * @param path
 * @param argv
 * @param envp
 */
n_errable_t syscall_exec(n_string_t path, n_vec_t argv, n_vec_t envp) {
    char *c_path = string_to_cstr(&path);
    char **c_args = strings_to_cstrs(NULL, &argv);
    char **c_envs = strings_to_cstrs(NULL, &envp);

    // 一旦调用成功,当前进程会被占用
#ifdef __WINDOWS
    int result = _execve(c_path, (const char *const *) c_args, (const char *const *) c_envs);
#else
    int result = execve(c_path, c_args, c_envs);
#endif
    int code = errno;
    free(c_path);
    free(c_args);
    free(c_envs);
    if (result == -1) {
        rti_throw(rti_uv_errset(uv_translate_sys_error(code)));
        return rti_errable(0);
    }

    rti_throw("io.OTHER");
    return rti_errable(0);
}

// 使用 waitpid, 返回值为 exit status
n_u32_t syscall_wait(n_int_t pid) {
    int status;
#ifdef __WINDOWS
    intptr_t result = _cwait(&status, (intptr_t) pid, _WAIT_CHILD);
#else
    int result = waitpid((pid_t) pid, &status, 0);
#endif
    if (result == -1) {
        rti_throw(rti_uv_errset(uv_translate_sys_error(errno)));
        return 0;
    }

    return (n_u32_t) status;
}

n_errable_t syscall_call6(n_int_t number, n_uint_t a1, n_uint_t a2, n_uint_t a3, n_uint_t a4, n_uint_t a5, n_uint_t a6) {
#ifdef __WINDOWS
    (void) number;
    (void) a1;
    (void) a2;
    (void) a3;
    (void) a4;
    (void) a5;
    (void) a6;
    rti_throw("io.OTHER");
    return rti_errable(0);
#else
    int64_t result = syscall(number, a1, a2, a3, a4, a5, a6);

    if (result == -1) {
        rti_throw(rti_uv_errset(uv_translate_sys_error(errno)));
        return rti_errable(0);
    }
    return rti_errable((n_int_t) result);
#endif
}
