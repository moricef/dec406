/**
 * @file compat.h
 * @brief What the scanner needs and Windows (MinGW-w64) does differently.
 *
 * On POSIX systems these are the plain system calls.
 */
#ifndef COMPAT_H
#define COMPAT_H

#include <stdio.h>

/* Anonymous read/write temporary file, removed when closed. Windows'
 * tmpfile() creates it in the root of the drive, which needs an
 * administrator: compat.c uses the user's temporary folder. */
#ifdef _WIN32
FILE *compat_tmpfile(void);
#define COMPAT_DEVNULL "NUL"
#else
#define compat_tmpfile tmpfile
#define COMPAT_DEVNULL "/dev/null"
#endif

/* Process set-up, first thing in main(): line-buffered stdout; on Windows
 * also LF line ends and an UTF-8 console. */
void compat_init(void);

/* Calls on_stop(0) on Ctrl-C and on a termination request (SIGTERM; on
 * Windows Ctrl-Break and closing the console window). */
void compat_on_stop(void (*on_stop)(int));

#endif /* COMPAT_H */
