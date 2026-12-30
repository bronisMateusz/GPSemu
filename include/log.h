#pragma once

#include <pspiofilemgr.h>
#include <pspthreadman.h>
#include <psprtc.h>

/* Short step log in ms0:/SEPLUGINS/GPSEMU/log.txt with the time of every line. The
 * plugin starts with every program, so runs follow one another in one file; past
 * MAX_LOG it becomes log_prev.txt and a new one begins:
 * hook setup and network events only, a handful of lines per session — never from the
 * GPS hooks, which apps call several times a second. */
#define GPS_LOG_FILE "ms0:/SEPLUGINS/GPSEMU/log.txt"
#define MAX_LOG (32 * 1024)
#define GPS_LOG_PREV "ms0:/SEPLUGINS/GPSEMU/log_prev.txt"


/* Written straight to the card (open/append/close per line), so the last line survives
 * a hard crash and marks the step that crashed. */
static char logMidLine;

static void log_raw(const char *s) {
    SceUID fd = sceIoOpen(GPS_LOG_FILE, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_APPEND, 0777);
    if (fd < 0) return;
    ScePspDateTime t;
    if (!logMidLine && sceRtcGetCurrentClockLocalTime(&t) >= 0) {
        const int parts[3] = {t.hour, t.minute, t.second};
        char stamp[9];
        for (int i = 0; i < 3; i++) {
            stamp[i * 3] = '0' + parts[i] / 10;
            stamp[i * 3 + 1] = '0' + parts[i] % 10;
            stamp[i * 3 + 2] = i < 2 ? ':' : ' ';
        }
        sceIoWrite(fd, stamp, 9);
    }
    const int length = strlen_c(s);
    logMidLine = length > 0 && s[length - 1] != '\n';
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

/* From module_start: put the log aside once it has grown. */
static void log_start(void) {
    sceIoMkdir("ms0:/SEPLUGINS/GPSEMU", 0777);
    SceIoStat stat;
    if (sceIoGetstat(GPS_LOG_FILE, &stat) < 0 || stat.st_size < MAX_LOG) return;
    sceIoRemove(GPS_LOG_PREV);
    sceIoRename(GPS_LOG_FILE, GPS_LOG_PREV);
}
