#ifndef NVX_WINSYS_WIN32_H
#define NVX_WINSYS_WIN32_H

#include <windows.h>

#include "nvx_winsys.h"

int NvxWinsysInitHdc(NVX_WINSYS_DEVICE *device, HDC hdc);
/* WDDM D3DKMTEscape transport (Vista+): nonzero when NvxWinsysInitHdc chose it. */
int NvxWinsysIsKmt(const NVX_WINSYS_DEVICE *device);
/* Send a raw NVX KMD escape (src_wddm/include/nvx_escape.h envelope) over the
 * KMT transport. 1 when D3DKMTEscape succeeded; the caller checks the status. */
int NvxWinsysKmtRawEscape(NVX_WINSYS_DEVICE *device, void *priv, uint32_t bytes);

#endif
