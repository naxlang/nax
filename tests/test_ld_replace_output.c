#include "src/ld/ld_output.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <windows.h>

static const char output[] = "test_ld_replace_output.bin";

static void diagnostic(void *context, ld_diag_level_t level,
                       const char *message) {
    (void) level;
    snprintf(context, 256, "%s", message);
}

static HANDLE open_output(void) {
    HANDLE file = CreateFileA(output, GENERIC_READ, FILE_SHARE_READ, NULL,
                              OPEN_EXISTING, 0, NULL);
    assert(file != INVALID_HANDLE_VALUE);
    return file;
}

static DWORD WINAPI close_soon(void *file) {
    Sleep(200);
    CloseHandle(file);
    return 0;
}

int main(void) {
    char message[256] = "";
    ld_options_t options = {0};
    options.diagnostic = diagnostic;
    options.diagnostic_context = message;
    const uint8_t first[] = {1}, second[] = {2};
    assert(ld_write_file_atomic(&options, output, first, 1U, true) == LD_OK);

    /* As a virus scanner does: another handle keeps the file for a moment. */
    HANDLE thread = CreateThread(NULL, 0, close_soon, open_output(), 0, NULL);
    assert(thread);
    assert(ld_write_file_atomic(&options, output, second, 1U, true) == LD_OK);
    WaitForSingleObject(thread, INFINITE);
    FILE *file = fopen(output, "rb");
    assert(file && fgetc(file) == 2);
    fclose(file);

    /* A file that stays open is an error. */
    HANDLE kept = open_output();
    assert(ld_write_file_atomic(&options, output, first, 1U, true) ==
           LD_OUTPUT_ERROR);
    assert(strstr(message, "Windows error 5"));
    CloseHandle(kept);
    remove(output);
    return 0;
}
