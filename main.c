#include <pspsdk.h>
#include <pspkernel.h>
#include <pspsysmem_kernel.h>
#include <systemctrl.h>
#include <kubridge.h>
#include <pspiofilemgr.h>
#include <psprtc.h>
#include <psputils.h>
#include "include/gps.h"

void memset_c(void* a, char v, const int size) {
   for (int i = 0; i < size; i++) ((char*)a)[i] = v;
}

void memcpy_c(char* a, const char* b, const int size) {
   for (int i = 0; i < size; i++) a[i] = b[i];
}

int strcmp_c(const char* a, const char* b) {
   int i = 0;
   while (a[i] != '\0' && a[i] == b[i]) i++;
   return (unsigned char)a[i] - (unsigned char)b[i];
}

int strlen_c(const char* a) {
   int i = 0;
   while (a[i] != '\0') i++;
   return i;
}

#define EXPORT __attribute__((used))
PSP_MODULE_INFO("GPSEMU", PSP_MODULE_USER, 1, 0);
PSP_MAIN_THREAD_ATTR(PSP_THREAD_ATTR_VFPU);
PSP_HEAP_SIZE_KB(512);

#define GPS_OFF   0
#define GPS_ON    3

volatile char isOpen;
volatile u32 gpsLock;
volatile Pck tcpData;
volatile char netStarted;

#include "include/llsc-atomic.h"
#include "include/log.h"
#include "include/net.h"

/* --- GPS driver hooks ---------------------------------------------------------------
 * NIDs of library "sceUsbGps" (module sceUSBGps_Driver), as resolved by Kommander and
 * listed by PPSSPP. Upstream v1.1 hooked Close under 0x54D26AA4, which is really
 * GetInitDataLocation; v1.2 swapped those two NIDs to the values below. */
#define NID_OPEN              0x9F267D34
#define NID_CLOSE             0x6EED4811
#define NID_GET_STATE         0x7C16AC3A
#define NID_GET_DATA          0x934EC2B2
#define NID_GET_INIT_LOCATION 0x54D26AA4
#define NID_SAVE_INIT_DATA    0x69E4AAA8

/* Open/Close still run the real driver function first (through a trampoline): the
 * driver's own state set up by Open is needed by sceUsbActivate, which Kommander calls
 * after Open — with Open faked, the console crashed right there. Games activate before
 * Open, which is why they never hit it. The real result is ignored: there is no
 * receiver, we are the receiver. */
static u32 tramp[3][4] __attribute__((aligned(16)));
static u32 (*real_open)(void), (*real_close)(void);

u32 hook_sceUsbGpsOpen(void) {
   if (real_open) real_open();
   isOpen = GPS_ON;
   return 0;
}

u32 hook_sceUsbGpsClose(void) {
   isOpen = GPS_OFF;
   if (real_close) real_close();
   return 0;
}

u32 hook_sceUsbGpsGetData(Gps * gpsData, SatList * satData) {
   if (gpsData == NULL && satData == NULL) return 0;
   mutexLock(&gpsLock);
   if (gpsData) *gpsData = tcpData.gpsData;
   if (satData) *satData = tcpData.satData;
   mutexUnlock(&gpsLock);
   return 0;
}

u32 hook_sceUsbGpsGetState(u32 * gpsState) {
   if (gpsState) *gpsState = isOpen;
   return 0;
}

u32 hook_sceUsbGpsNoop(void) {
   return 0;
}

/* sceUsbGetState: apps that talk to the real PSP-290 (Kommander) wait for "cable
 * connected" (0x20) after sceUsbActivate. There is no cable, so while our receiver is
 * open report it as connected; otherwise pass the real state through. */
#define NID_USB_GET_STATE 0xC21645A4
#define USB_CABLE_CONNECTED 0x020
#define USB_CONNECTION_ESTABLISHED 0x002
int (*real_sceUsbGetState)(void) = NULL;
static char usbStatePatched;
int hook_sceUsbGetState(void) {
   int state = real_sceUsbGetState ? real_sceUsbGetState() : 0;
   if (isOpen == GPS_ON && state >= 0) state |= USB_CABLE_CONNECTED | USB_CONNECTION_ESTABLISHED;
   return state;
}

/* Hooks are installed by overwriting the start of each driver function with a jump to
 * ours, not by replacing syscall table entries (sctrlHENPatchSyscall): Kommander builds
 * its own syscall stubs with sctrlKernelQuerySystemCall(original address), which fails
 * once the table no longer holds the original — its GPS start then aborted. With the
 * table untouched, games and Kommander both reach the original, which jumps here. */
#define MAX_PATCHES 8
static u32 patchAt[MAX_PATCHES];
static u32 patchTo[MAX_PATCHES];
static int patchCount;

/* Runs in kernel mode (kuKernelCall): driver code lives in kernel memory. The jump goes
 * to our code through its kernel mirror (0x88… = same RAM as user 0x08…). */
static int kernel_write_patches(void) {
   for (int i = 0; i < patchCount; i++) {
      u32 *code = (u32 *) patchAt[i];
      code[0] = 0x08000000 | ((patchTo[i] & 0x0FFFFFFF) >> 2);   /* j hook */
      code[1] = 0;                                                /* nop (delay slot) */
   }
   sceKernelDcacheWritebackInvalidateAll();
   sceKernelIcacheInvalidateAll();
   return 0;
}

static u32 queue_patch(u32 nid, void *hook) {
   const char *mods[] = {"sceUSBGps_Driver", "sceUSB_GPS_Driver", "sceUsbGps_Driver"};
   u32 addr = 0;
   for (int i = 0; i < 3 && addr == 0; i++) addr = sctrlHENFindFunction(mods[i], "sceUsbGps", nid);
   log_hex(addr ? "  hook nid" : "  MISSING nid", nid);
   if (addr == 0 || patchCount >= MAX_PATCHES) return 0;
   patchAt[patchCount] = addr;
   patchTo[patchCount] = (u32) hook;
   patchCount++;
   return addr;
}

/* Instructions that can't be moved into a trampoline: branches and jumps (PC-relative
 * or with a delay slot). */
static int movable(u32 insn) {
   const u32 op = insn >> 26;
   if (op == 0) { const u32 fn = insn & 0x3F; return fn != 0x08 && fn != 0x09; }  /* jr, jalr */
   if (op == 1 || op == 2 || op == 3) return 0;                                  /* regimm, j, jal */
   if (op >= 4 && op <= 7) return 0;                                             /* beq…bgtz */
   if (op >= 0x14 && op <= 0x17) return 0;                                       /* branch likely */
   return 1;
}

/* Kernel mode (kuKernelCall): reads the driver's first two instructions. */
static u32 peekAddr, peekOut[2];
static int kernel_peek(void) {
   peekOut[0] = ((u32 *) peekAddr)[0];
   peekOut[1] = ((u32 *) peekAddr)[1];
   return 0;
}

/* Trampoline: the two instructions our jump overwrites, then a jump back past them.
 * Called through the kernel mirror (0x8…) so its j stays in the driver's segment. */
static void *make_trampoline(int slot, u32 addr) {
   if (addr == 0) return NULL;
   struct KernelCallArg args;
   memset_c(&args, 0, sizeof(args));
   peekAddr = addr;
   kuKernelCall(kernel_peek, &args);
   log_hex("  first insn", peekOut[0]);
   log_hex("  second insn", peekOut[1]);
   if (!movable(peekOut[0]) || !movable(peekOut[1])) {
      log_msg("  not movable, real call skipped");
      return NULL;
   }
   tramp[slot][0] = peekOut[0];
   tramp[slot][1] = peekOut[1];
   tramp[slot][2] = 0x08000000 | (((addr + 8) & 0x0FFFFFFF) >> 2);   /* j addr+8 */
   tramp[slot][3] = 0;                                                /* nop */
   return (void *) (0x80000000 | (u32) tramp[slot]);
}

/* Every time the GPS driver starts: an app may unload and reload it (Kommander does when
 * a start attempt fails), and each new instance has to be patched again. */
void module_patch_sceUsbGps() {
   log_msg("sceUSBGps_Driver starting");
   isOpen = GPS_OFF;

   patchCount = 0;
   const u32 openAddr = queue_patch(NID_OPEN, hook_sceUsbGpsOpen);
   const u32 closeAddr = queue_patch(NID_CLOSE, hook_sceUsbGpsClose);
   /* Build trampolines from the original code before it is overwritten. */
   real_open = make_trampoline(0, openAddr);
   real_close = make_trampoline(1, closeAddr);
   queue_patch(NID_GET_STATE, hook_sceUsbGpsGetState);
   queue_patch(NID_GET_DATA, hook_sceUsbGpsGetData);
   queue_patch(NID_GET_INIT_LOCATION, hook_sceUsbGpsNoop);
   queue_patch(NID_SAVE_INIT_DATA, hook_sceUsbGpsNoop);
   struct KernelCallArg args;
   memset_c(&args, 0, sizeof(args));
   const int ret = kuKernelCall(kernel_write_patches, &args);
   log_hex("hooks written, kuKernelCall", (u32) ret);

   if (!usbStatePatched) {
      /* Same jump + trampoline as Open/Close. Redirecting its syscall table entry to our
       * function instead (sctrlHENPatchSyscall) crashed Kommander on the first call. The
       * USB bus driver stays loaded, so this is done once. */
      const u32 addr = sctrlHENFindFunction("sceUSB_Driver", "sceUsb", NID_USB_GET_STATE);
      log_hex("sceUsbGetState", addr);
      real_sceUsbGetState = make_trampoline(2, addr);
      if (real_sceUsbGetState) {
         patchCount = 0;
         patchAt[patchCount] = addr;
         patchTo[patchCount] = (u32) hook_sceUsbGetState;
         patchCount++;
         kuKernelCall(kernel_write_patches, &args);
         usbStatePatched = 1;
         log_msg("sceUsbGetState hooked");
      }
   }

   if (!netStarted) {
      netStarted = 1;
      tcpData = dummyGpsDataGenerator();
      mutexUnlock(&gpsLock);
      module_net_setup();
   }
}

STMOD_HANDLER _StartModuleHandler;
int StartModuleHandler(SceModule * module) {
   const int ret = _StartModuleHandler == NULL ? 0 : _StartModuleHandler(module);
   if (strcmp_c(module->modname, "sceUSBGps_Driver") == 0) module_patch_sceUsbGps();
   return ret;
}

EXPORT int module_start(SceSize args, void *argp) {
   isOpen = GPS_OFF;
   netStarted = 0;
   gpsLock = 0;
   log_start();
   log_msg("--- GPSemu v8 loaded");
      _StartModuleHandler = sctrlHENSetStartModuleHandler(StartModuleHandler);
   return 0;
}

EXPORT int module_stop(SceSize args, void *argp) {
   module_net_close();
   return 0;
}
