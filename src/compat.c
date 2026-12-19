/* compat.c — see compat.h. */
#define _GNU_SOURCE
#include "compat.h"

#ifndef _WIN32

#include <signal.h>
#include <string.h>

void compat_init(void) {
    /* Line-buffer stdout: on a pipe it would otherwise be block-buffered
     * while stderr never is, so `2>&1 | tee` interleaves decoder output
     * (printf) with diagnostics (DIAG, stderr) in the wrong order. */
    setvbuf(stdout, NULL, _IOLBF, 0);
}

void compat_on_stop(void (*on_stop)(int)) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_stop;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
}

#else

#include <windows.h>
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>

void compat_init(void) {
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stderr), _O_BINARY);
    /* Windows has no line buffering. */
    setvbuf(stdout, NULL, _IONBF, 0);
    SetConsoleOutputCP(CP_UTF8);
}

FILE *compat_tmpfile(void) {
    wchar_t dir[MAX_PATH + 1], path[MAX_PATH + 1];
    DWORD n = GetTempPathW(MAX_PATH + 1, dir);
    if (n == 0 || n > MAX_PATH || !GetTempFileNameW(dir, L"d4", 0, path)) return NULL;
    int fd = _wopen(path, _O_RDWR | _O_CREAT | _O_TRUNC | _O_BINARY | _O_TEMPORARY, _S_IREAD | _S_IWRITE);
    if (fd < 0) { DeleteFileW(path); return NULL; }
    FILE *f = _fdopen(fd, "w+b");
    if (!f) _close(fd);
    return f;
}

static void (*stop_fn)(int);

static BOOL WINAPI console_event(DWORD type) {
    if (stop_fn) stop_fn(0);
    /* Windows ends the process as soon as this returns for a closed window:
     * leave main() the time to stop the receiver. */
    if (type == CTRL_CLOSE_EVENT || type == CTRL_SHUTDOWN_EVENT) Sleep(5000);
    return TRUE;
}

void compat_on_stop(void (*on_stop)(int)) {
    stop_fn = on_stop;
    SetConsoleCtrlHandler(console_event, TRUE);
}

#endif
