#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "src/build/build.h"
#include "tests/test.h"

/**
 * Append one line of the target's stdout, '\n' included, to buf. println writes straight to the fd, so a line the
 * target printed is in the pipe already.
 */
static void read_line(int fd, char *buf, size_t cap, size_t *len) {
    while (*len < cap - 1) {
        ssize_t n = read(fd, buf + *len, 1);
        if (n != 1) {
            fprintf(stderr, "the target exited before printing a whole line, got so far: %.*s\n", (int) *len, buf);
            exit(1);
        }
        *len += 1;
        if (buf[*len - 1] == '\n') {
            break;
        }
    }
    buf[*len] = '\0';
}

/**
 * The target prints "ready" once its handlers are in place, then a line per signal it receives. Each signal is sent
 * only after the line of the previous one arrived: a fixed sleep raced with a slow start (a signal before
 * signal.notify kills the target) and with a slow handler (SIGKILL before the last lines).
 */
int main(void) {
    feature_test_build();

    int fd[2];
    if (pipe(fd) == -1) {
        perror("pipe failed");
        exit(1);
    }

    pid_t pid = fork();
    if (pid == 0) {
        close(fd[0]);
        dup2(fd[1], STDOUT_FILENO);
        close(fd[1]);
        if (WORKDIR) {
            chdir(WORKDIR);
        }
        char *argv[] = {BUILD_OUTPUT, NULL};
        execvp(BUILD_OUTPUT, argv);
        exit(EXIT_FAILURE);
    }
    close(fd[1]);

    // a target that never gets ready must not hang the suite
    alarm(60);

    char ready[64];
    size_t ready_len = 0;
    read_line(fd[0], ready, sizeof(ready), &ready_len);
    assertf(str_equal(ready, "ready\n"), "unexpected first line: %s", ready);

    int signals[] = {SIGUSR1, SIGUSR2, SIGTERM, SIGINT, SIGUSR1, SIGUSR2};
    char buf[1024];
    size_t len = 0;
    for (int i = 0; i < sizeof(signals) / sizeof(signals[0]); ++i) {
        kill(pid, signals[i]);
        read_line(fd[0], buf, sizeof(buf), &len);
    }

    kill(pid, SIGKILL);
    int status;
    waitpid(pid, &status, 0);
    close(fd[0]);

    char *str = dsprintf("received signal:  %d\n"
                         "received signal:  %d\n"
                         "received signal:  %d\n"
                         "received signal:  %d\n"
                         "received signal:  %d\n"
                         "received signal:  %d\n", SIGUSR1, SIGUSR2, SIGTERM, SIGINT, SIGUSR1, SIGUSR2);
    assert_string_equal(buf, str);
    return 0;
}
