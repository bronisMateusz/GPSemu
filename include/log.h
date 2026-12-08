#pragma once

#include <pspiofilemgr.h>
#include <pspthreadman.h>

/* Short step log in ms0:/SEPLUGINS/GPSEMU/log.txt (truncated when the plugin starts):
 * hook setup and network events only, a handful of lines per session — never from the
 * GPS hooks, which apps call several times a second. */
#define GPS_LOG_FILE "ms0:/SEPLUGINS/GPSEMU/log.txt"


/* Written straight to the card (open/append/close per line), so the last line survives
 * a hard crash and marks the step that crashed. */
static void log_raw(const char *s) {
    SceUID fd = sceIoOpen(GPS_LOG_FILE, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_APPEND, 0777);
    if (fd < 0) return;
    sceIoWrite(fd, s, strlen_c(s));
    sceIoClose(fd);
}

static void log_hex(const char *label, u32 value) {
    char line[96];
    int n = 0;
    while (label[n] != 0 && n < 80) { line[n] = label[n]; n++; }
    line[n++] = ' ';
    line[n++] = '0';
    line[n++] = 'x';
    for (int shift = 28; shift >= 0; shift -= 4) line[n++] = "0123456789ABCDEF"[(value >> shift) & 0xF];
    line[n++] = '\n';
    line[n] = 0;
    log_raw(line);
}

static void log_msg(const char *label) {
    log_raw(label);
    log_raw("\n");
}

/* From module_start: truncate the file and start the writer. */
static void log_start(void) {
    sceIoMkdir("ms0:/SEPLUGINS/GPSEMU", 0777);
    SceUID fd = sceIoOpen(GPS_LOG_FILE, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
    if (fd >= 0) sceIoClose(fd);
}
