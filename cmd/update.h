#ifndef NAX_CMD_UPDATE_H
#define NAX_CMD_UPDATE_H

#include "config/config.h"
#include "src/build/config.h"
#include "utils/exec.h"
#include "utils/helper.h"
#include <getopt.h>
#include <stdio.h>
#include <string.h>

static inline char *fetch_latest_release_tag() {
    char *workdir = get_workdir();
    char *command = "curl -fsSL https://api.github.com/repos/naxlang/nax/releases/latest | grep '\"tag_name\"' | head -n1 | sed -E 's/.*\"([^\"]+)\".*/\\1/' | tr -d '\\r\\n'";
    return command_output(workdir, command);
}

static inline bool prompt_confirm_update() {
    char input[8] = {0};
    printf("Proceed with update? [y/N]: ");
    if (!fgets(input, sizeof(input), stdin)) {
        return false;
    }
    return input[0] == 'y' || input[0] == 'Y';
}

/**
 * The install script (INSTALL.sh) replaces the toolchain in NAX_INSTALL. With the bin directory in PATH it leaves the
 * configuration of the shell alone.
 */
static inline bool run_install_script(char *install_root, char *tag) {
    char *command = dsprintf("script=$(curl -fsSL https://naxlang.org/install) && "
                             "printf '%%s\\n' \"$script\" | PATH='%s/bin':\"$PATH\" NAX_INSTALL='%s' bash -s '%s'",
                             install_root, install_root, tag);
    fflush(stdout);
    int status = system(command);
    free(command);
    return status == 0;
}

static inline void print_update_usage() {
    printf("Usage: nax update [--check] [--yes] [--force]\n");
}

void cmd_update_entry(int argc, char **argv) {
    struct option long_options[] = {
            {"check", no_argument, NULL, 1},
            {"yes", no_argument, NULL, 2},
            {"force", no_argument, NULL, 3},
            {NULL, 0, NULL, 0}};

    int option_index = 0;
    int c;
    bool check_only = false;
    bool auto_yes = false;
    bool force_update = false;

    while ((c = getopt_long(argc, argv, "", long_options, &option_index)) != -1) {
        switch (c) {
            case 1: {
                check_only = true;
                break;
            }
            case 2: {
                auto_yes = true;
                break;
            }
            case 3: {
                force_update = true;
                break;
            }
            default: {
                print_update_usage();
                return;
            }
        }
    }

    char *latest_tag = fetch_latest_release_tag();
    if (!latest_tag || strlen(latest_tag) == 0) {
        printf("Failed to look up the latest version, check the network and that curl is installed.\n");
        exit(1);
    }

    printf("Current version: %s\n", BUILD_VERSION);
    printf("Latest version:  %s\n", latest_tag);
    if (str_equal(BUILD_VERSION, latest_tag) && !force_update) {
        printf("Nax is up to date.\n");
        return;
    }
    if (check_only) {
        printf("Update available.\n");
        return;
    }

    char *install_root = nax_root_from_running_executable();
    if (!install_root) {
        printf("Failed to determine the installation directory from the running nax.\n");
        exit(1);
    }
    printf("Install root:    %s\n", install_root);

    if (!auto_yes && !prompt_confirm_update()) {
        printf("Update canceled.\n");
        return;
    }
    if (!run_install_script(install_root, latest_tag)) {
        printf("Update failed.\n");
        exit(1);
    }
}

#endif //NAX_CMD_UPDATE_H
