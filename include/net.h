#pragma once

#include <pspnet.h>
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

volatile char tryInit;
volatile SceUID netThid;
volatile short selectedNetwork;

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
    } else return 0;

    int stateLast = -1;
    int err = sceNetApctlConnect(idx);
    while (netThid >= 0) {
        int state;
        sceNetApctlGetState(&state);
        if (state > stateLast) stateLast = state;
        if (state == 4) return 1;
        sceKernelDelayThreadCB(50 * 1000);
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
    for (short net = 1; netThid >= 0 && net < 100; net++) if (join_network(net, fd, ssid[0] == 0 ? NULL : ssid) == 1) return net;
    e: if (fd > 0) sceIoClose(fd);
    return -1;
}

int module_event_thread(SceSize, void *) {
    const short prev = selectedNetwork;
    selectedNetwork = -1;
    join_network(prev, -1, NULL);
    if (netThid >= 0) selectedNetwork = prev;

    netThid = -1;
    sceKernelExitDeleteThread(0);
    return 0;
}

void module_event_handler(int, int state, int, int, void *) {
    if (state != PSP_NET_APCTL_STATE_DISCONNECTED || selectedNetwork < 0) return;
    
    netThid = sceKernelCreateThread("gpse_et", module_event_thread, 0x17, 1024 * 8, PSP_THREAD_ATTR_USER, NULL);
    sceKernelStartThread(netThid, 0, NULL);
}

/* What we brought up ourselves. An app with its own networking (Kommander) may already
 * have the modules loaded and the stack running; then each call fails, we use what's
 * there, and on the way out only undo our own part — never the app's network. */
static char ownCommon, ownInet, ownNet, ownInetInit, ownApctl;

void module_setup_net() {
    ownCommon = sceUtilityLoadNetModule(PSP_NET_MODULE_COMMON) == 0;
    ownInet = sceUtilityLoadNetModule(PSP_NET_MODULE_INET) == 0;

    /* The app already runs its own network stack (apctl answers): touch nothing.
     * sceNetInit does NOT fail when called a second time — it re-creates the stack's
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
    while (tryInit == 1) {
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
        sceKernelDelayThreadCB(10000);
    }
    return (netgateway) {""};
}

#define LEBE(x) ((unsigned short)((((x) & 0x00FF) << 8) | (((x) & 0xFF00) >> 8)))
int module_connect_server(const char* gateway) {
    const unsigned short port = 52380;

    struct sockaddr_in server_addr;
    memset_c(&server_addr, 0, sizeof(server_addr));

    server_addr.sin_family = AF_INET;
    server_addr.sin_port = LEBE(port);

    sceNetInetInetPton(AF_INET, gateway, &server_addr.sin_addr);

    while (tryInit == 1) {
        /* Wi-Fi gone while retrying: let the caller rejoin it first. */
        int state = 0;
        if (sceNetApctlGetState(&state) != 0 || state != 4) return -1;

        const int sock = sceNetInetSocket(AF_INET, SOCK_STREAM, 0);
        if (sock < 0) {
            sceKernelDelayThreadCB(100000);
            continue;
        }
        const int c = sceNetInetConnect(sock, (struct sockaddr *) &server_addr, sizeof(server_addr));
        if (c == 0) return sock;
        sceNetInetClose(sock);
        sceKernelDelayThreadCB(1000000);
    }

    return -1;
}

/* Returns when the link to the phone is lost (recv error, timeout, short read, or send
 * error) so the caller can reconnect. Previously errors were ignored and the loop kept
 * using a dead socket forever, e.g. after the PSP slept or the hotspot dropped — the
 * game then stayed on the last position. */
/* TCP may deliver the 244-byte packet in pieces (common over Wi-Fi). Read until the
 * whole packet is in; only a real error, a closed connection or the timeout fail. */
static int module_recv_full(const int sock, void *buf, const int len) {
    int got = 0;
    while (got < len) {
        const int n = sceNetInetRecv(sock, (char *) buf + got, len - got, 0);
        if (n <= 0) return -1;
        got += n;
    }
    return got;
}

void module_handle_server(const int sock) {
    /* A dead link must not block recv() forever, but an iPhone can go quiet for a few
     * seconds while its screen locks — 3 s was too short and dropped the link on every
     * lock. 15 s rides that out; a slept PSP is caught anyway by the failing send().
     * PSP takes the timeout in microseconds. */
    unsigned int timeout = 15 * 1000 * 1000;
    sceNetInetSetsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

    while (tryInit == 1) {
        const char msg = '\n';
        Pck recv = {};
        const int bytes = module_recv_full(sock, &recv, sizeof(Pck));

        if (bytes != sizeof(Pck)) return;   /* error / timeout / closed */

        mutexLock(&gpsLock);
        tcpData = recv;
        mutexUnlock(&gpsLock);

        for (int i = 0; tryInit == 1 && i < 200; i++) sceKernelDelayThreadCB(1000);
        if (tryInit == 1 && sceNetInetSend(sock, &msg, 1, 0) < 0) return;
    }
}


/* After the PSP sleeps its Wi-Fi is down and nothing brings it back (the disconnect
 * handler doesn't manage it), so actively rejoin the saved hotspot: ask for a connect
 * whenever the link is idle-disconnected, at most every ~5 s, until we have an IP. */
static void module_ensure_wifi(const short net) {
    for (int i = 0; tryInit == 1 && !module_wifi_up(); i++) {
        int state = 0;
        if (i % 50 == 0 && sceNetApctlGetState(&state) == 0 && state == 0) {
            sceNetApctlConnect(net);
        }
        sceKernelDelayThreadCB(100000);
    }
}

int module_net_thread(SceSize, void *) {
    module_setup_net();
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
        sceNetApctlAddHandler(module_event_handler, NULL);
    }

    /* Keep serving: when the link drops, get Wi-Fi back (rejoining actively if needed),
     * look up the gateway again and reconnect to the phone. */
    while (tryInit == 1) {
        if (net > 0) module_ensure_wifi(net);
        else while (tryInit == 1 && !module_wifi_up()) sceKernelDelayThreadCB(500000);

        const netgateway netg = module_find_server();
        if (netg.gateway[0] == 0) break;

        const int sock = module_connect_server(netg.gateway);
        if (sock < 0) continue;   /* Wi-Fi went away while connecting: start over */

        log_msg("net: connected to phone");
        module_handle_server(sock);
        sceNetInetClose(sock);
        log_msg("net: link to phone lost");

        for (int i = 0; tryInit == 1 && i < 1000; i++) sceKernelDelayThreadCB(1000);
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
    tryInit = 1;
    /* 32 KB is plenty for this thread; the original 128 KB came out of the host app's
     * memory, which apps that budget their RAM (Kommander) don't expect. */
    netThid = sceKernelCreateThread("gpse_nt", module_net_thread, 0x17, 1024 * 32, PSP_THREAD_ATTR_USER, NULL);
    log_hex("net: thread", (u32) netThid);
    if (netThid >= 0) sceKernelStartThread(netThid, 0, NULL);
}

void module_net_close() {
    selectedNetwork = -1;
    const SceUID thread = netThid;
    SceUInt max = 1000000;
    netThid = -1;
    if (thread >= 0) sceKernelWaitThreadEndCB(thread, &max);
}
