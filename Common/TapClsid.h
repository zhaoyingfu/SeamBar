#pragma once
#include <guiddef.h>

// {B5C1E0A2-6E4F-4C1D-9B2E-7A1D3F5C8E42}
inline const GUID CLSID_SeamBarTap =
    { 0xB5C1E0A2, 0x6E4F, 0x4C1D, { 0x9B, 0x2E, 0x7A, 0x1D, 0x3F, 0x5C, 0x8E, 0x42 } };

#define IMB_EVT_READY    L"Local\\SeamBarTapReady"
#define IMB_EVT_HIT      L"Local\\SeamBarTapHit"
#define IMB_EVT_STOP     L"Local\\SeamBarTapStop"
#define IMB_EVT_RESTORED L"Local\\SeamBarTapRestored"
