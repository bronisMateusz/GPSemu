#pragma once

#include <pspnet.h>
#include <errno.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <pspnet_inet.h>
#include <pspnet_apctl.h>
#include <psputility_modules.h>
#include <psputility.h>
#include <pspdisplay.h>
#include <pspiofilemgr.h>

#pragma pack(push, 1)

typedef struct {
    char gateway[16];
} netgateway;

#pragma pack(pop)

volatile SceUID netThid = -1;
volatile short selectedNetwork = -1;

char join_network(const short idx, SceUID fd, const char* ssid) {
    netData name;
    if (sceUtilityCheckNetParam(idx) != 0) return 0;
    sceUtilityGetNetParam(idx, 0, &name);

    if (ssid != NULL) {
        if (strcmp_c(name.asString, ssid) != 0) return 0;
    } else if (fd > 0) {
        sceIoWrite(fd, name.asString, strlen_c(name.asString));
        sceIoWrite(fd, "\n", 1);
        return 0;
    } else if (fd != -2) return 0;

    while (netThid >= 0) {
        int state = 0;
        sceNetApctlGetState(&state);
        if (state == 4) return 1;

        if (state == 0) {
            sceNetApctlConnect(idx);
            for (int i = 0; netThid >= 0 && i < 10; i++) sceKernelDelayThreadCB(50 * 1000);
        } else sceKernelDelayThreadCB(50 * 1000);
    }
    return 0;
}

#define GPS_CONFIG_FOLDER "ms0:/SEPLUGINS/GPSEMU"
#define GPS_CONFIG_FILE GPS_CONFIG_FOLDER "/wifi.txt"
short module_find_net() {
    sceIoMkdir(GPS_CONFIG_FOLDER, 0777);
    SceUID fd = sceIoOpen(GPS_CONFIG_FILE, PSP_O_RDONLY, 0777);
    char ssid[128];
    memset_c(ssid, 0, sizeof(ssid));
    if (fd <= 0) {
        fd = sceIoOpen(GPS_CONFIG_FILE, PSP_O_WRONLY | PSP_O_CREAT, 0777);
    } else {
        int size = sceIoLseek32(fd, 0, PSP_SEEK_END);
        if (size <= 0) goto e;
        if (size > 127) size = 127;
        sceIoLseek32(fd, 0, PSP_SEEK_SET);
        char buf[size+1];
        const int term = sceIoRead(fd, buf, size);
        sceIoClose(fd);
        fd = -1;
        if (term != size) return -1;
        buf[size] = 0;
        for (int i = 0; i < term && i < 127; i++) {
            ssid[i] = buf[i];
            if (ssid[i] == '\n' || ssid[i] == 0) {
                ssid[i] = 0;
                break;
            }
        }
    }
    for (short net = 1; netThid >= 0 && net < 100; net++) {
        if (join_network(net, fd, ssid[0] == 0 ? NULL : ssid) == 1) {
            if (fd > 0) sceIoClose(fd);
            return net;
        }
    }
    e: if (fd > 0) sceIoClose(fd);
    return -1;
}

/* What we brought up ourselves. An app with its own networking (Kommander) may already
 * have the modules loaded and the stack running; then each call fails, we use what's
 * there, and on the way out only undo our own part, never the app's network. */
static char ownCommon, ownInet, ownNet, ownInetInit, ownApctl;

void module_setup_net() {
    ownCommon = sceUtilityLoadNetModule(PSP_NET_MODULE_COMMON) == 0;
    ownInet = sceUtilityLoadNetModule(PSP_NET_MODULE_INET) == 0;

    /* The app already runs its own network stack (apctl answers): touch nothing.
     * sceNetInit does NOT fail when called a second time: it re-creates the stack's
     * memory pool under the app, which crashed Kommander right after GPS started. */
    int state = 0;
    if (!ownCommon && sceNetApctlGetState(&state) == 0) {
        log_hex("net: app's own stack in use, apctl state", (u32) state);
        return;
    }

    ownNet = sceNetInit(128 * 1024, 42, 4 * 1024, 42, 4 * 1024) == 0;
    ownInetInit = sceNetInetInit() == 0;
    ownApctl = sceNetApctlInit(0x8000, 48) == 0;
    log_hex("net: own modules/net/inet/apctl",
            (ownCommon << 16) | (ownInet << 12) | (ownNet << 8) | (ownInetInit << 4) | ownApctl);
}

static void module_teardown_net() {
    if (ownApctl) sceNetApctlTerm();
    if (ownInetInit) sceNetInetTerm();
    if (ownNet) sceNetTerm();
    if (ownInet) sceUtilityUnloadNetModule(PSP_NET_MODULE_INET);
    if (ownCommon) sceUtilityUnloadNetModule(PSP_NET_MODULE_COMMON);
    ownApctl = ownInetInit = ownNet = ownInet = ownCommon = 0;
}

/* Wi-Fi up (state 4 = got IP)? */
static int module_wifi_up() {
    int state = 0;
    return sceNetApctlGetState(&state) == 0 && state == 4;
}

netgateway module_find_server() {
    int state = 0;
    if (sceNetApctlGetState(&state) == 0 && state == 4) {
        union SceNetApctlInfo info;
        if (sceNetApctlGetInfo(PSP_NET_APCTL_INFO_GATEWAY, &info) == 0) {
            netgateway gateway;
            memcpy_c(gateway.gateway, info.gateway, 16);
            gateway.gateway[15] = 0;
            log_raw("net: gateway ");
            log_msg(gateway.gateway);
            return gateway;
        }
    }
    return (netgateway) {""};
}

#define LEBE(x) ((unsigned short)((((x) & 0x00FF) << 8) | (((x) & 0xFF00) >> 8)))
/* The stack may report its own BSD number or the SDK's. */
#define IS_REFUSED(error) ((error) == ECONNREFUSED || (error) == 61)

#define CONNECT_TIMEOUT 3000000
/* Attempts in a row without any answer before the Wi-Fi link itself is taken for dead. */
#define MAX_UNANSWERED 3

/* One attempt, given up after CONNECT_TIMEOUT: a plain connect blocks for over a minute
 * when the phone doesn't answer. Returns 0 or the stack's error (-1 = no answer). */
static int connect_once(const int sock, const struct sockaddr_in *addr) {
    int on = 1, off = 0;
    sceNetInetSetsockopt(sock, SOL_SOCKET, SO_NONBLOCK, &on, sizeof(on));
    sceNetInetConnect(sock, (const struct sockaddr *) addr, sizeof(*addr));

    const SceUInt start = sceKernelGetSystemTimeLow();
    while (netThid >= 0 && (sceKernelGetSystemTimeLow() - start) < CONNECT_TIMEOUT) {
        /* Only a connected socket has a peer. */
        struct sockaddr_in peer;
        socklen_t len = sizeof(peer);
        if (sceNetInetGetpeername(sock, (struct sockaddr *) &peer, &len) == 0) {
            sceNetInetSetsockopt(sock, SOL_SOCKET, SO_NONBLOCK, &off, sizeof(off));
            return 0;
        }
        int error = 0;
        len = sizeof(error);
        if (sceNetInetGetsockopt(sock, SOL_SOCKET, SO_ERROR, &error, &len) == 0 && error != 0)
            return error;
        sceKernelDelayThreadCB(50 * 1000);
    }
    return -1;
}

/* Returns a connected socket, or -1 when Wi-Fi went down or has to be joined again
 * (then *linkDead is set). */
int module_connect_server(const char* gateway, char *linkDead) {
    const unsigned short port = 52380;

    struct sockaddr_in server_addr;
    memset_c(&server_addr, 0, sizeof(server_addr));

    server_addr.sin_family = AF_INET;
    server_addr.sin_port = LEBE(port);

    sceNetInetInetPton(AF_INET, gateway, &server_addr.sin_addr);

    int unanswered = 0, lastError = 0;
    *linkDead = 0;
    while (netThid >= 0) {
        if (!module_wifi_up()) {
            log_msg("net: Wi-Fi down while connecting");
            return -1;
        }

        const int sock = sceNetInetSocket(AF_INET, SOCK_STREAM, 0);
        if (sock < 0) {
            sceKernelDelayThreadCB(100000);
            continue;
        }
        const int error = connect_once(sock, &server_addr);
        if (error == 0) return sock;
        sceNetInetClose(sock);

        /* Once per kind of error, not per attempt: the app may be off for hours. */
        if (error != lastError) log_hex("net: connect failed, error", (u32) error);
        lastError = error;

        /* Refused = the phone is there, only the app isn't listening: just keep trying. */
        unanswered = IS_REFUSED(error) ? 0 : unanswered + 1;
        if (unanswered >= MAX_UNANSWERED) {
            *linkDead = 1;
            return -1;
        }
        sceKernelDelayThreadCB(1000000);
    }

    return -1;
}

/* Leaves the hotspot, so that join_network joins it afresh: apctl can go on reporting
 * "connected" on a link that no longer carries anything. */
static void module_leave_wifi() {
    log_msg("net: joining Wi-Fi again");
    sceNetApctlDisconnect();
    for (int i = 0; netThid >= 0 && i < 100; i++) {
        int state = 0;
        if (sceNetApctlGetState(&state) != 0 || state == 0) break;
        sceKernelDelayThreadCB(50 * 1000);
    }
}

/* The phone answers every request, five times a second: a few seconds without a packet
 * mean the connection is dead. (It used to be 30 s of a frozen position.) */
#define LASTRECV_TIMEOUT 3000000
/* A link that ended sooner than this is not opened again at once: when it keeps failing
 * right away, reconnecting would run in a tight loop. */
#define SHORT_LINK 2000000
static const char *const LINK_SILENT = "phone went silent";
/* With the error of the network call that failed. */
static const char *link_failed(const char *call) {
    log_hex(call, (u32) sceNetInetGetErrno());
    return "network error";
}
/* Returns why the connection ended, for the log. */
const char *module_handle_server(const int sock) {
    Pck pkt;
    size_t offset = 0;
    const char msg = '\n';

    SceUInt lastRecv = sceKernelGetSystemTimeLow();
    SceUInt lastSend = lastRecv;

    while (netThid >= 0) {
        fd_set readfds;
        FD_ZERO(&readfds);
        FD_SET(sock, &readfds);

        SceNetInetTimeval tv = {0, 50 * 1000};
        const int sel = sceNetInetSelect(sock + 1, &readfds, NULL, NULL, &tv);
        if (sel < 0) return link_failed("net: select error");

        const SceUInt now = sceKernelGetSystemTimeLow();

        if (sel > 0 && FD_ISSET(sock, &readfds)) {
            const int bytes = sceNetInetRecv(sock, (char *)&pkt + offset, sizeof(Pck) - offset, 0);
            if (bytes == 0) return "closed by phone";
            if (bytes < 0) return link_failed("net: recv error");

            lastRecv = now;
            offset += bytes;

            if (offset == sizeof(Pck)) {
                mutexLock(&gpsLock);
                tcpData = pkt;
                mutexUnlock(&gpsLock);
                offset = 0;
            }
        } else if ((now - lastRecv) >= LASTRECV_TIMEOUT) return module_wifi_up() ? LINK_SILENT : "Wi-Fi down";

        if ((now - lastSend) >= 200000) {
            if (sceNetInetSend(sock, &msg, 1, 0) <= 0) return link_failed("net: send error");
            lastSend = now;
        }
    }
    return "plugin stopping";
}

int module_net_thread(SceSize, void *) {
    module_setup_net();
    int powerSave = -1;
    sceUtilityGetSystemParamInt(PSP_SYSTEMPARAM_ID_INT_WLAN_POWERSAVE, &powerSave);
    log_hex("net: WLAN power save", (u32) powerSave);
    short net;
    if (module_wifi_up()) {
        /* The app is already online (e.g. Kommander joined the hotspot itself): use
         * that link as it is and leave joining/rejoining to the app. */
        net = 0;
        log_msg("net: already connected, using the app's Wi-Fi");
    } else {
        net = module_find_net();
        log_hex("net: joined config", (u32) net);
        if (net < 0) goto done;
        selectedNetwork = net;
    }

    while (netThid >= 0) {
        if (net > 0) {
            if (join_network(net, -2, NULL) != 1) break;
        } else {
            while (netThid >= 0 && !module_wifi_up()) sceKernelDelayThreadCB(500000);
            if (netThid < 0) break;
        }

        const netgateway netg = module_find_server();
        if (netg.gateway[0] == 0) {
            sceKernelDelayThreadCB(10000);
            continue;
        }

        char linkDead = 0;
        const int sock = module_connect_server(netg.gateway, &linkDead);
        if (sock >= 0) {
            log_msg("net: connected to phone");
            const SceUInt start = sceKernelGetSystemTimeLow();
            const char *reason = module_handle_server(sock);
            sceNetInetClose(sock);
            log_raw("net: link to phone lost: ");
            log_msg(reason);
            /* Every minute or two an iPhone's hotspot stops delivering to the PSP, while what
             * the PSP sends still arrives. Connecting again on the same Wi-Fi link never
             * worked then, joining afresh always did. */
            linkDead = reason == LINK_SILENT;
            if ((sceKernelGetSystemTimeLow() - start) < SHORT_LINK) sceKernelDelayThreadCB(1000000);
        }
        if (linkDead && net > 0) module_leave_wifi(); /* net == 0: the link is the app's, leave it alone */
    }

    done:
    log_msg("net: thread done");
    selectedNetwork = -1;
    netThid = -1;
    module_teardown_net();
    sceKernelExitDeleteThread(0);
    return 0;
}

void module_net_setup() {
    if (netThid >= 0) return;
    /* 32 KB is plenty for this thread; the original 128 KB came out of the host app's
     * memory, which apps that budget their RAM (Kommander) don't expect. */
    const SceUID thid = sceKernelCreateThread("gpse_nt", module_net_thread, 0x17, 1024 * 32, PSP_THREAD_ATTR_USER, NULL);
    log_hex("net: thread", (u32) thid);
    if (thid >= 0) {
        netThid = thid;
        sceKernelStartThread(thid, 0, NULL);
    }
}

void module_net_close() {
    selectedNetwork = -1;
    const SceUID thread = netThid;
    netThid = -1;
    if (thread >= 0) {
        SceUInt max = 1000000;
        sceKernelWaitThreadEndCB(thread, &max);
    }
}
