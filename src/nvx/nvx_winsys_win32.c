#include "nvx_winsys_win32.h"
#include <string.h>
#include <stdlib.h>
#if defined(NVX_WIN98_DIOC)
#include "nvx_winsys_win9x.h"
#endif

#if !defined(NVX_WIN98_DIOC)
/* The transport DC belongs to one display device. A process that changes the
 * display mode (3DMark05 going fullscreen) can leave the old DC unable to
 * reach the miniport: every escape then returns 0 and all GPU allocation
 * fails. Keep the device name and re-create the DC when an escape fails. */
typedef struct nvx_hdc_transport {
   HDC hdc;
   char device[CCHDEVICENAME];
} nvx_hdc_transport;

static int
nvx_winsys_escape_hdc(void *opaque, uint32_t escape, uint32_t input_bytes,
                      const void *input, uint32_t output_bytes, void *output)
{
   nvx_hdc_transport *t = (nvx_hdc_transport *)opaque;
   /* Preserve ExtEscape's numeric result. Readback callers use it to verify
    * the exact byte count, while other ABI calls only test for nonzero. */
   int r = ExtEscape(t->hdc, (int)escape, (int)input_bytes, (LPCSTR)input,
                     (int)output_bytes, (LPSTR)output);
   if (r <= 0) {
      HDC fresh = CreateDCA("DISPLAY", t->device, NULL, NULL);
      if (fresh) {
         int r2 = ExtEscape(fresh, (int)escape, (int)input_bytes, (LPCSTR)input,
                            (int)output_bytes, (LPSTR)output);
         if (r2 > 0) {
            DeleteDC(t->hdc);
            t->hdc = fresh;
            return r2;
         }
         DeleteDC(fresh);
      }
   }
   return r;
}

static void
nvx_winsys_release_hdc(void *opaque)
{
   nvx_hdc_transport *t = (nvx_hdc_transport *)opaque;
   DeleteDC(t->hdc);
   free(t);
}
#endif

#if !defined(NVX_WIN98_DIOC)
/* ---------------------------------------------------------------------------
 * WDDM (Vista+) transport. A WDDM display has no DrvEscape, so ExtEscape cannot
 * reach the NVX miniport. The NVX KMD instead accepts D3DKMTEscape private data
 * in its own envelope (src_wddm/include/nvx_escape.h, mirrored here) and
 * forwards NVX_ESC_XDDM requests to the same miniport 3D/RMAPI IOCTLs that XP's
 * DrvEscape reaches. XP's gdi32 has no D3DKMT exports, so XP never takes this
 * path; a Vista+ adapter that does not answer NVX_ESC_PING falls back to the
 * HDC transport. */
#define NVX_KMT_ESC_MAGIC 0x5845564eu /* 'NVEX' */
#define NVX_KMT_ESC_PING 1
#define NVX_KMT_ESC_XDDM 3
typedef struct {
   unsigned int magic, op, status, arg0, arg1, arg2;
} nvx_kmt_esc_header;
typedef struct {
   HDC hDc;
   UINT hAdapter;
   LUID AdapterLuid;
   UINT VidPnSourceId;
} nvx_kmt_open_adapter;
typedef struct {
   UINT hAdapter, hDevice, Type, Flags;
   void *pPrivateDriverData;
   UINT PrivateDriverDataSize;
   UINT hContext;
} nvx_kmt_escape_args;
typedef LONG (APIENTRY *nvx_pfn_kmt_open)(nvx_kmt_open_adapter *);
typedef LONG (APIENTRY *nvx_pfn_kmt_escape)(const nvx_kmt_escape_args *);

typedef struct nvx_kmt_transport {
   UINT adapter;
   nvx_pfn_kmt_escape escape;
} nvx_kmt_transport;

/* GetDC(NULL) is the virtual-screen DC: with two attached displays
 * D3DKMTOpenAdapterFromHdc on it yields a handle whose escapes never reach the
 * KMD. Open a DC of the primary display device instead. */
static HDC
nvx_kmt_open_primary_dc(void)
{
   typedef BOOL (WINAPI *pfn_enum)(LPCSTR, DWORD, PDISPLAY_DEVICEA, DWORD);
   /* Resolved at run time: NT 4.0's user32 has no EnumDisplayDevicesA. */
   HMODULE user = GetModuleHandleA("user32.dll");
   pfn_enum enum_devices = user ? (pfn_enum)GetProcAddress(user, "EnumDisplayDevicesA") : NULL;
   DISPLAY_DEVICEA dd;
   DWORD i;
   char name[sizeof(dd.DeviceName)] = "";
   if (!enum_devices)
      return NULL;
   for (i = 0;; i++) {
      memset(&dd, 0, sizeof(dd));
      dd.cb = sizeof(dd);
      if (!enum_devices(NULL, i, &dd, 0))
         break;
      if ((dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) &&
          !(dd.StateFlags & DISPLAY_DEVICE_MIRRORING_DRIVER)) {
         if (!name[0] || (dd.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE))
            lstrcpynA(name, dd.DeviceName, sizeof(name));
         if (dd.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE)
            break;
      }
   }
   return name[0] ? CreateDCA("DISPLAY", name, NULL, NULL) : NULL;
}

static int
nvx_kmt_send(nvx_kmt_transport *k, void *priv, uint32_t bytes)
{
   nvx_kmt_escape_args e;
   memset(&e, 0, sizeof(e));
   e.hAdapter = k->adapter;
   e.Type = 0; /* D3DKMT_ESCAPE_DRIVERPRIVATE */
   e.pPrivateDriverData = priv;
   e.PrivateDriverDataSize = bytes;
   return k->escape(&e) == 0;
}

static nvx_kmt_transport *
nvx_kmt_open(void)
{
   HMODULE gdi = GetModuleHandleA("gdi32.dll");
   nvx_pfn_kmt_open open_adapter;
   nvx_pfn_kmt_escape escape;
   nvx_kmt_open_adapter oa;
   nvx_kmt_esc_header ping;
   nvx_kmt_transport *k;
   HDC dc;
   LONG st;

   if (!gdi)
      return NULL;
   open_adapter = (nvx_pfn_kmt_open)GetProcAddress(gdi, "D3DKMTOpenAdapterFromHdc");
   escape = (nvx_pfn_kmt_escape)GetProcAddress(gdi, "D3DKMTEscape");
   if (!open_adapter || !escape)
      return NULL;
   dc = nvx_kmt_open_primary_dc();
   if (!dc)
      return NULL;
   memset(&oa, 0, sizeof(oa));
   oa.hDc = dc;
   st = open_adapter(&oa);
   DeleteDC(dc);
   if (st != 0)
      return NULL;
   k = (nvx_kmt_transport *)calloc(1, sizeof(*k));
   if (!k)
      return NULL;
   k->adapter = oa.hAdapter;
   k->escape = escape;
   memset(&ping, 0, sizeof(ping));
   ping.magic = NVX_KMT_ESC_MAGIC;
   ping.op = NVX_KMT_ESC_PING;
   ping.status = 0xFFFFFFFFu;
   if (!nvx_kmt_send(k, &ping, sizeof(ping)) || ping.status != 0) {
      free(k);
      return NULL;
   }
   return k;
}

/* NVX_WINSYS_ESCAPE with ExtEscape's contract: 0 on failure, otherwise the
 * byte count the miniport returned (1 when it returned none). */
static int
nvx_winsys_escape_kmt(void *opaque, uint32_t escape, uint32_t input_bytes,
                      const void *input, uint32_t output_bytes, void *output)
{
   nvx_kmt_transport *k = (nvx_kmt_transport *)opaque;
   uint32_t span = input_bytes > output_bytes ? input_bytes : output_bytes;
   uint8_t stackbuf[sizeof(nvx_kmt_esc_header) + 1024];
   uint8_t *buf = stackbuf;
   nvx_kmt_esc_header *h;
   int ret = 0;

   if (sizeof(*h) + (size_t)span > sizeof(stackbuf)) {
      buf = (uint8_t *)malloc(sizeof(*h) + (size_t)span);
      if (!buf)
         return 0;
   }
   h = (nvx_kmt_esc_header *)buf;
   memset(h, 0, sizeof(*h));
   h->magic = NVX_KMT_ESC_MAGIC;
   h->op = NVX_KMT_ESC_XDDM;
   h->arg0 = escape;
   h->arg1 = input_bytes;
   h->arg2 = output_bytes;
   if (input_bytes)
      memcpy(h + 1, input, input_bytes);
   if (output_bytes > input_bytes)
      memset((uint8_t *)(h + 1) + input_bytes, 0, output_bytes - input_bytes);
   if (nvx_kmt_send(k, buf, (uint32_t)(sizeof(*h) + span)) && h->status == 0) {
      ret = (int)h->arg0;
      if (output_bytes && output)
         memcpy(output, h + 1, output_bytes);
   }
   if (buf != stackbuf)
      free(buf);
   return ret;
}

static void
nvx_winsys_release_kmt(void *opaque)
{
   free(opaque);
}

int
NvxWinsysIsKmt(const NVX_WINSYS_DEVICE *device)
{
   return device && device->escape == nvx_winsys_escape_kmt;
}

int
NvxWinsysKmtRawEscape(NVX_WINSYS_DEVICE *device, void *priv, uint32_t bytes)
{
   if (!NvxWinsysIsKmt(device) || !priv || bytes < sizeof(nvx_kmt_esc_header))
      return 0;
   return nvx_kmt_send((nvx_kmt_transport *)device->opaque, priv, bytes);
}
#else
int
NvxWinsysIsKmt(const NVX_WINSYS_DEVICE *device)
{
   (void)device;
   return 0;
}

int
NvxWinsysKmtRawEscape(NVX_WINSYS_DEVICE *device, void *priv, uint32_t bytes)
{
   (void)device; (void)priv; (void)bytes;
   return 0;
}
#endif

int
NvxWinsysInitHdc(NVX_WINSYS_DEVICE *device, HDC hdc)
{
#if defined(NVX_WIN98_DIOC)
   /* Win9x has no XDDM miniport escape callback behind this HDC. Use the
    * synchronous DIOC transport to the NVX VxD while keeping Mesa's existing
    * winsys and miniport ABI unchanged. */
   (void)hdc;
   return NvxWinsysInitWin9xVxd(device);
#else
   HDC transport;
   nvx_hdc_transport *tp;
   MONITORINFOEXA monitor;
   HWND window;
   nvx_kmt_transport *kmt;
   if (!device)
      return 0;
   memset(device, 0, sizeof(*device));
   /* WDDM: the NVX KMD answers D3DKMTEscape; prefer it over ExtEscape. */
   kmt = nvx_kmt_open();
   if (kmt) {
      if (NvxWinsysInit(device, nvx_winsys_escape_kmt, kmt)) {
         device->release_transport = nvx_winsys_release_kmt;
         return 1;
      }
      free(kmt);
      return 0;
   }
   if (!hdc) {
      device->InitFailure = NVX_WINSYS_INIT_HDC_MISSING;
      return 0;
   }
   /* WineD3D destroys its adapter-probe window/DC while Mesa retains the
    * process screen. Own the transport DC for the whole client lifetime. */
   memset(&monitor, 0, sizeof(monitor));
   monitor.cbSize = sizeof(monitor);
   window = WindowFromDC(hdc);
   if (!GetMonitorInfoA(MonitorFromWindow(window, MONITOR_DEFAULTTOPRIMARY),
                        (MONITORINFO *)&monitor)) {
      device->InitFailure = NVX_WINSYS_INIT_HDC_MONITOR;
      return 0;
   }
   transport = CreateDCA("DISPLAY", monitor.szDevice, NULL, NULL);
   if (!transport) {
      device->InitFailure = NVX_WINSYS_INIT_HDC_CREATE;
      return 0;
   }
   tp = (nvx_hdc_transport *)calloc(1, sizeof(*tp));
   if (!tp) {
      DeleteDC(transport);
      return 0;
   }
   tp->hdc = transport;
   lstrcpynA(tp->device, monitor.szDevice, sizeof(tp->device));
   if (!NvxWinsysInit(device, nvx_winsys_escape_hdc, tp)) {
      DeleteDC(transport);
      free(tp);
      return 0;
   }
   device->release_transport = nvx_winsys_release_hdc;
   return 1;
#endif
}
