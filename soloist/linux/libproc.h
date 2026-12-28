// What mac/run.c asks of macOS's libproc, from /proc.
#pragma once
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define PROC_PIDPATHINFO_MAXSIZE (PATH_MAX + 16)

// The program a process runs. Of one that was replaced on the disk since, Linux says " (deleted)" behind the old path.
static int proc_pidpath(int pid, void *out, uint32_t room) {
    char link[40];
    snprintf(link, sizeof link, "/proc/%d/exe", pid);
    ssize_t n = readlink(link, out, room);
    if (n <= 0) return 0;
    const char gone[] = " (deleted)";
    size_t g = sizeof gone - 1;
    if ((size_t)n > g && !memcmp((char *)out + n - g, gone, g)) n -= (ssize_t)g;
    return (int)n;
}
