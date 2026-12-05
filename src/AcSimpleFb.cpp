/*
 * Copyright (c) 2026, A64Core Contributors. All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "AcSimpleFb.h"

#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <kern/clock.h>
#include <libkern/OSAtomic.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <string.h>

// Forward declarations for IOSurface / IOSurfaceRoot / IOSurfaceSharedEvent
// exported by com.apple.iokit.IOSurface in the kernelcache.
class IOSurface : public OSObject {
public:
  uint32_t            getWidth () const;
  uint32_t            getHeight () const;
  uint32_t            getBytesPerRow () const;
  uint32_t            getPixelFormat () const;
  uint32_t            getSurfaceID () const;
  uint32_t            getCacheMode () const;
  uint32_t            getLockSeed () const;
  uint32_t            getUnlockSeed () const;
  IOMemoryDescriptor *getMemoryDescriptor () const;
};

class IOSurfaceRoot : public IOService {
public:
  IOSurface *lookupSurface (uint32_t surfaceID, task_t task);
  IOSurface *createSurface (task_t task, OSDictionary *properties);
};

class IOSurfaceSharedEvent : public OSObject {
public:
  static IOSurfaceSharedEvent *retainFromTask (task_t task, uint32_t portName);
  void                         signalCompleted (uint64_t value);
};

namespace {

static constexpr uint32_t kIomfbSwapRecSize      = 1416u;
static constexpr uint32_t kIomfbOffSwapRelVal    = 112u; // uint64_t
static constexpr uint32_t kIomfbOffLayerRelVals  = 120u; // uint64_t[4]
static constexpr uint32_t kIomfbOffSwapId        = 152u; // uint32_t
static constexpr uint32_t kIomfbOffSurfaceIds    = 156u; // uint32_t[4]
static constexpr uint32_t kIomfbOffSrcRects      = 172u; // int32_t[4][4]
static constexpr uint32_t kIomfbOffDstRects      = 268u; // int32_t[4][4]
static constexpr uint32_t kIomfbOffLayerMask     = 332u; // uint32_t bitmask (bits 0..3)
static constexpr uint32_t kIomfbOffSwapRelPort   = 696u; // uint32_t
static constexpr uint32_t kIomfbOffLayerRelPorts = 700u; // uint32_t[4]

static constexpr uint32_t kNotifyHotPlug    = 0u;
static constexpr uint32_t kNotifyPowerState = 1u;
static constexpr uint32_t kNotifySwapInfo   = 3u;
static constexpr uint32_t kNotifySwapVbl    = 5u;

static constexpr uint32_t kSwapInfoQueueCap    = 0x1040u;
static constexpr uint32_t kNotifyInfoNameCount = 27u;

static void
CleanAndInvalidateCpuCacheRange (const void *va, size_t len)
{
  if ((va == nullptr) || (len == 0u)) {
    return;
  }
  uintptr_t start = reinterpret_cast<uintptr_t> (va) & ~static_cast<uintptr_t> (63u);
  uintptr_t end   = (reinterpret_cast<uintptr_t> (va) + len + 63u) & ~static_cast<uintptr_t> (63u);
  for (uintptr_t cur = start; cur < end; cur += 64u) {
    __asm__ volatile ("dc civac, %0" ::"r"(cur) : "memory");
  }
  __asm__ volatile ("dsb sy" ::: "memory");
}

static void
CleanCpuCacheLinesNoBarrier (const void *va, size_t len)
{
  if ((va == nullptr) || (len == 0u)) {
    return;
  }
  uintptr_t start = reinterpret_cast<uintptr_t> (va) & ~static_cast<uintptr_t> (63u);
  uintptr_t end   = (reinterpret_cast<uintptr_t> (va) + len + 63u) & ~static_cast<uintptr_t> (63u);
  for (uintptr_t cur = start; cur < end; cur += 64u) {
    __asm__ volatile ("dc cvac, %0" ::"r"(cur) : "memory");
  }
}

static const char *const kNotifyInfoNames[kNotifyInfoNameCount] = {
  "Layer_0_CRC",       "Layer_1_CRC",          "Layer_2_CRC",
  "Blend_CRC",         "ColorManager_CRC",     "Dither_CRC",
  "Presentation_time", "Presentation_delta",   "Requested_presentation",
  "Issued_time",       "Performance_headroom", "Min_FrameTime",
  "Max_FrameTime",     "Frame_APCE",           "Bright_ScalingFactor",
  "BrightOut_NoScale", "RTPLC_Bright_Capped",  "RTPLC_RT_Trig",
  "RTPLC_Nits_Cap",    "GP0_Max_BW",           "GP1_Max_BW",
  "GP2_Max_BW",        "GP0_Obs_BW",           "GP1_Obs_BW",
  "GP2_Obs_BW",        "Vbl_FrameTime",        "Last_Fence_or_Event_Time",
};

static IOSurfaceRoot *
FindIOSurfaceRoot ()
{
  OSDictionary *matching = IOService::serviceMatching ("IOSurfaceRoot");
  if (matching == nullptr) {
    return nullptr;
  }
  IOService *svc = IOService::waitForMatchingService (matching, 2000000000ULL);
  matching->release ();
  return reinterpret_cast<IOSurfaceRoot *> (svc);
}

static void
SetDictU32 (OSDictionary *dict, const char *key, uint32_t val)
{
  if (OSNumber *num = OSNumber::withNumber (val, 32u)) {
    dict->setObject (key, num);
    num->release ();
  }
}

static void
SetDictU64 (OSDictionary *dict, const char *key, uint64_t val)
{
  if (OSNumber *num = OSNumber::withNumber (val, 64u)) {
    dict->setObject (key, num);
    num->release ();
  }
}

static void
SetDictBool (OSDictionary *dict, const char *key, bool val)
{
  dict->setObject (key, val ? kOSBooleanTrue : kOSBooleanFalse);
}

static void
SetDictStr (OSDictionary *dict, const char *key, const char *val)
{
  if (OSString *str = OSString::withCString (val)) {
    dict->setObject (key, str);
    str->release ();
  }
}

static IOPMPowerState gSimpleFbPowerStates[2] = {
  {1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
  {1, kIOPMDeviceUsable | kIOPMPowerOn, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0},
};

static volatile SInt32 gSimpleFbActive = 0;

static OSDictionary *
CreateColorModeDict (uint32_t id, uint32_t depth, uint32_t colorimetry, uint32_t score)
{
  OSDictionary *cm = OSDictionary::withCapacity (12u);
  if (cm == nullptr) {
    return nullptr;
  }
  SetDictU32 (cm, "StandardType", 2u);
  SetDictU32 (cm, "ElementType", 1u);
  SetDictU32 (cm, "ID", id);
  SetDictU32 (cm, "Depth", depth);
  SetDictU32 (cm, "PixelEncoding", 0u); // RGB 4:4:4
  SetDictU32 (cm, "Colorimetry", colorimetry);
  SetDictU32 (cm, "EOTF", 0u);         // SDR gamma
  SetDictU32 (cm, "DynamicRange", 0u); // Full range
  SetDictU32 (cm, "SupportsDSC", 0u);
  SetDictU32 (cm, "Score", score);
  SetDictBool (cm, "IsVirtual", false);
  return cm;
}

static void
SignalSharedEventPort (task_t task, uint32_t portName, uint64_t value)
{
  if ((task == nullptr) || (portName == 0u)) {
    return;
  }
  IOSurfaceSharedEvent *evt = IOSurfaceSharedEvent::retainFromTask (task, portName);
  if (evt != nullptr) {
    evt->signalCompleted (value);
    evt->release ();
  }
}

static inline uint32_t
ConvertPixelToBgra (uint32_t px, uint32_t pixelFormat)
{
  if ((pixelFormat == 0x52474241u) || (pixelFormat == 0x41424752u)) {
    return (px & 0xFF00FF00u) | ((px & 0x00FF0000u) >> 16) | ((px & 0x000000FFu) << 16);
  }
  return px;
}

static inline uint32_t
BlendPremulSrcOver (uint32_t dst, uint32_t src)
{
  uint32_t sa = src >> 24;
  if (sa == 0xFFu) {
    return src;
  }
  if (sa == 0u) {
    return dst;
  }
  uint32_t inv = 255u - sa;
  uint32_t rb  = (src & 0x00FF00FFu) + ((((dst & 0x00FF00FFu) * inv) >> 8) & 0x00FF00FFu);
  uint32_t ag  = ((src >> 8) & 0x00FF00FFu) + (((((dst >> 8) & 0x00FF00FFu) * inv) >> 8) & 0x00FF00FFu);
  if ((rb & 0x00000100u) != 0u) {
    rb = (rb & 0xFFFF0000u) | 0x000000FFu;
  }
  if ((rb & 0x01000000u) != 0u) {
    rb = (rb & 0x0000FFFFu) | 0x00FF0000u;
  }
  if ((ag & 0x00000100u) != 0u) {
    ag = (ag & 0xFFFF0000u) | 0x000000FFu;
  }
  if ((ag & 0x01000000u) != 0u) {
    ag = (ag & 0x0000FFFFu) | 0x00FF0000u;
  }
  return (rb & 0x00FF00FFu) | ((ag & 0x00FF00FFu) << 8);
}

} // namespace

OSDefineMetaClassAndStructors (AcSimpleFb, IOMobileFramebuffer)
  OSDefineMetaClassAndStructors (IOMobileFramebufferSimpleUserClient, IOUserClient)

  // ============================================================================
  // AcSimpleFb
  // ============================================================================

  void AcSimpleFb::publishDisplayProperties ()
{
  setProperty ("IOUserClientClass", "IOMobileFramebufferSimpleUserClient");
  setProperty ("primary", 0ULL, 32u);
  setProperty ("external", true);
  setProperty ("NormalModeActive", true);
  setProperty ("NormalModeEnable", true);
  setProperty ("DisplayWidth", mLogicalWidth, 32u);
  setProperty ("DisplayHeight", mLogicalHeight, 32u);
  setProperty ("canvas-width", mLogicalWidth, 32u);
  setProperty ("canvas-height", mLogicalHeight, 32u);
  setProperty ("GainMapVersion", 0ULL, 32u);
  setProperty ("PixelClock", 260000000u, 32u);
  setProperty ("IOMFBSupportsXFlip", true);
  setProperty ("IOMFBSupportsYFlip", true);
  setProperty ("IOMFBSupportsICC", false);
  setProperty ("IOMFBIsHiloDevice", false);
  setProperty ("ExternalAppleLook", false);
  setProperty ("IOMFBAllowAnnouncingPTS", true);
  setProperty ("IOMFB_KTRACE_API_VERSION", "3.1");
  setProperty ("IOMFBUUID", "A64C0001-0000-0000-0000-000000000001");
  setProperty ("SupportsRotation", false);
  setProperty ("SystemConsoleMode", false);

  if (OSDictionary *transport = OSDictionary::withCapacity (2u)) {
    SetDictStr (transport, "Downstream", "MIPI");
    SetDictStr (transport, "Upstream", "MIPI");
    setProperty ("Transport", transport);
    transport->release ();
  }

  // Request full-frame base layers on every swap so software compositors do not
  // rely on GPU-accelerated cross-page copy_surface() between swapchain pages.
  if (OSDictionary *layers = OSDictionary::withCapacity (2u)) {
    SetDictU32 (layers, "FullFrameRequired", 1u);
    SetDictU32 (layers, "MaxNumLayers", 4u);
    setProperty ("IOMFBNumLayers", layers);
    layers->release ();
  }

  if (OSDictionary *stride = OSDictionary::withCapacity (2u)) {
    SetDictU32 (stride, "StrideLinearHorizontal", 64u);
    SetDictU32 (stride, "StrideLinearVertical", 1u);
    setProperty ("DisplayPipeStrideRequirements", stride);
    stride->release ();
  }

  if (OSDictionary *align = OSDictionary::withCapacity (4u)) {
    SetDictU32 (align, "DefaultStride", 0u);
    SetDictU32 (align, "LinearX_Alignment", 64u);
    SetDictU32 (align, "LinearY_Alignment", 1u);
    SetDictU32 (align, "PlaneBaseAlignmentLinear", 64u);
    setProperty ("DisplayPipePlaneBaseAlignment", align);
    align->release ();
  }

  if (OSDictionary *scale = OSDictionary::withCapacity (4u)) {
    SetDictU32 (scale, "RGBLayer_MaxScale", 4u);
    SetDictU32 (scale, "RGBLayer_MinScaleFraction", 2u);
    SetDictU32 (scale, "YUVLayer_MaxScale", 4u);
    SetDictU32 (scale, "YUVLayer_MinScaleFraction", 2u);
    setProperty ("IOMFBScalingLimits", scale);
    scale->release ();
  }

  if (OSDictionary *maxSrc = OSDictionary::withCapacity (8u)) {
    SetDictU32 (maxSrc, "MaxSrcBufferWidth", 8192u);
    SetDictU32 (maxSrc, "MaxSrcBufferHeight", 8192u);
    SetDictU32 (maxSrc, "MaxSrcRectWidth", 8192u);
    SetDictU32 (maxSrc, "MaxSrcRectTotal", 33177600u);
    SetDictU32 (maxSrc, "IOMFBCompressionSupport", 0u);
    SetDictU32 (maxSrc, "IOMFBAsyncRGBCompressionSupport", 0u);
    SetDictU32 (maxSrc, "IOMFBMaxCompressedSizeInBytes", 0u);
    if (OSArray *pipeW = OSArray::withCapacity (4u)) {
      for (uint32_t i = 0; i < 4u; i++) {
        if (OSNumber *n = OSNumber::withNumber (4096u, 32u)) {
          pipeW->setObject (n);
          n->release ();
        }
      }
      maxSrc->setObject ("MaxSrcRectWidthForPipe", pipeW);
      pipeW->release ();
    }
    if (OSArray *pipeH = OSArray::withCapacity (4u)) {
      for (uint32_t i = 0; i < 4u; i++) {
        if (OSNumber *n = OSNumber::withNumber (4096u, 32u)) {
          pipeH->setObject (n);
          n->release ();
        }
      }
      maxSrc->setObject ("MaxSrcRectHeightForPipe", pipeH);
      pipeH->release ();
    }
    setProperty ("IOMFBMaxSrcPixels", maxSrc);
    maxSrc->release ();
  }

  if (OSDictionary *refresh = OSDictionary::withCapacity (6u)) {
    SetDictU64 (refresh, "displayMinRefreshInterval", 71582788ULL);
    SetDictU64 (refresh, "displayMaxRefreshInterval", 71582788ULL);
    SetDictU64 (refresh, "displayMinRefreshIntervalMachTime", mRefreshTicks);
    SetDictU64 (refresh, "displayMaxRefreshIntervalMachTime", mRefreshTicks);
    SetDictU64 (refresh, "displayRefreshStep", 0ULL);
    SetDictU64 (refresh, "displayRefreshStepMachTime", 0ULL);
    setProperty ("IOMFBDisplayRefresh", refresh);
    refresh->release ();
  }

  if (OSDictionary *attrs = OSDictionary::withCapacity (20u)) {
    SetDictU32 (attrs, "NativeFormatHorizontalPixels", mLogicalWidth);
    SetDictU32 (attrs, "NativeFormatVerticalPixels", mLogicalHeight);
    SetDictU32 (attrs, "MinimumRefreshRate", 60u);
    SetDictU32 (attrs, "MaximumRefreshRate", 60u);
    SetDictU32 (attrs, "PortID", 0u);
    SetDictU32 (attrs, "AspectRatio", 10u);
    SetDictU32 (attrs, "PreciseAspectRatio",
                (mLogicalHeight > 0u) ? (uint32_t)(((uint64_t)mLogicalWidth << 16) / mLogicalHeight)
                                      : (16u << 16) / 10u);
    SetDictU32 (attrs, "MaxHorizontalImageSize", 27u);
    SetDictU32 (attrs, "MaxVerticalImageSize", 17u);
    SetDictBool (attrs, "DefaultColorSpaceIsSRGB", true);
    SetDictBool (attrs, "SupportsSuspend", true);
    SetDictBool (attrs, "SupportsStandby", true);
    SetDictBool (attrs, "SupportsActiveOff", true);
    SetDictBool (attrs, "SupportsVariableRefreshRate", false);
    SetDictBool (attrs, "HasHDMILegacyEDID", false);

    if (OSDictionary *prod = OSDictionary::withCapacity (8u)) {
      SetDictStr (prod, "ManufacturerID", "A64");
      SetDictStr (prod, "ProductName", "A64Core SimpleFb");
      SetDictStr (prod, "AlphanumericSerialNumber", "0000000000001");
      SetDictU32 (prod, "LegacyManufacturerID", 0x04D4u);
      SetDictU32 (prod, "ProductID", 0x0001u);
      SetDictU32 (prod, "SerialNumber", 1u);
      SetDictU32 (prod, "YearOfManufacture", 2026u);
      SetDictU32 (prod, "WeekOfManufacture", 1u);
      attrs->setObject ("ProductAttributes", prod);
      prod->release ();
    }

    if (OSDictionary *wp = OSDictionary::withCapacity (3u)) {
      SetDictU32 (wp, "X", 20544u);
      SetDictU32 (wp, "Y", 21568u);
      SetDictU32 (wp, "Gamma", 144179u);
      attrs->setObject ("DefaultWhitePoint", wp);
      if (OSArray *wps = OSArray::withCapacity (1u)) {
        wps->setObject (wp);
        attrs->setObject ("WhitePoints", wps);
        wps->release ();
      }
      wp->release ();
    }

    if (OSDictionary *chrom = OSDictionary::withCapacity (3u)) {
      auto addPt = [&] (const char *name, uint32_t x, uint32_t y) {
        if (OSDictionary *pt = OSDictionary::withCapacity (2u)) {
          SetDictU32 (pt, "X", x);
          SetDictU32 (pt, "Y", y);
          chrom->setObject (name, pt);
          pt->release ();
        }
      };
      addPt ("Red", 41943u, 21627u);
      addPt ("Green", 19661u, 39322u);
      addPt ("Blue", 9830u, 3932u);
      attrs->setObject ("Chromaticity", chrom);
      chrom->release ();
    }

    setProperty ("DisplayAttributes", attrs);
    attrs->release ();
  }

  OSArray *colorElements = OSArray::withCapacity (2u);
  if (colorElements != nullptr) {
    if (OSDictionary *cm8 = CreateColorModeDict (1u, 8u, 10u, 242999u)) {
      colorElements->setObject (cm8);
      cm8->release ();
    }
    if (OSDictionary *cm10 = CreateColorModeDict (2u, 10u, 10u, 442999u)) {
      colorElements->setObject (cm10);
      cm10->release ();
    }
    setProperty ("ColorElements", colorElements);
  }

  auto createTimingDict = [&] (uint32_t id, uint32_t w, uint32_t h, bool isPreferred, bool isVirtual,
                               uint32_t timingType, uint32_t score) -> OSDictionary * {
    OSDictionary *mode = OSDictionary::withCapacity (20u);
    if (mode == nullptr) {
      return nullptr;
    }
    SetDictU32 (mode, "StandardType", 1u);
    SetDictU32 (mode, "ElementType", 0u);
    SetDictU32 (mode, "ID", id);
    SetDictBool (mode, "IsSplit", false);
    SetDictBool (mode, "IsPromoted", false);
    SetDictBool (mode, "IsInterlaced", false);
    SetDictBool (mode, "IsOverscanned", false);
    SetDictBool (mode, "IsPreferred", isPreferred);
    SetDictBool (mode, "IsVirtual", isVirtual);
    SetDictU32 (mode, "HorizontalPipeCount", 1u);
    SetDictU32 (mode, "VerticalPipeCount", 1u);
    if (!isVirtual) {
      SetDictU32 (mode, "Score", score);
    }
    SetDictU32 (mode, "ScanInformation", 3u);
    SetDictU32 (mode, "TimingType", timingType);
    SetDictU32 (mode, "ValidPixelEncodings", 0xFFFFFFFFu);
    SetDictU32 (mode, "MinimumVariableRefreshRate", 0u);
    SetDictU32 (mode, "MaximumVariableRefreshRate", 0u);

    if (OSDictionary *hAttr = OSDictionary::withCapacity (9u)) {
      SetDictU32 (hAttr, "Active", w);
      SetDictU32 (hAttr, "FrontPorch", 48u);
      SetDictU32 (hAttr, "SyncWidth", 32u);
      SetDictU32 (hAttr, "BackPorch", 80u);
      SetDictU32 (hAttr, "Total", w + 160u);
      SetDictU32 (hAttr, "SyncPolarity", 0u);
      SetDictU32 (hAttr, "PixelRepetition", 0u);
      SetDictU32 (hAttr, "SyncRate", 0u);
      SetDictU32 (hAttr, "PreciseSyncRate", 0u);
      mode->setObject ("HorizontalAttributes", hAttr);
      hAttr->release ();
    }

    if (OSDictionary *vAttr = OSDictionary::withCapacity (9u)) {
      SetDictU32 (vAttr, "Active", h);
      SetDictU32 (vAttr, "FrontPorch", 3u);
      SetDictU32 (vAttr, "SyncWidth", 6u);
      SetDictU32 (vAttr, "BackPorch", 36u);
      SetDictU32 (vAttr, "Total", h + 45u);
      SetDictU32 (vAttr, "SyncPolarity", 1u);
      SetDictU32 (vAttr, "PixelRepetition", 0u);
      SetDictU32 (vAttr, "SyncRate", 60u << 16);
      SetDictU32 (vAttr, "PreciseSyncRate", 60u << 16);
      mode->setObject ("VerticalAttributes", vAttr);
      vAttr->release ();
    }

    if (colorElements != nullptr) {
      mode->setObject ("ColorModes", colorElements);
    }
    return mode;
  };

  if (OSArray *timings = OSArray::withCapacity (6u)) {
    OSArray *preferred = OSArray::withCapacity (1u);
    if (OSDictionary *nativeMode = createTimingDict (1u, mLogicalWidth, mLogicalHeight, true, false, 3u, 242999u)) {
      timings->setObject (nativeMode);
      if (preferred != nullptr) {
        preferred->setObject (nativeMode);
      }
      nativeMode->release ();
    }
    if ((mLogicalWidth >= 2048u) && (mLogicalHeight >= 1200u)) {
      uint32_t halfW = (mLogicalWidth / 2u) & ~1u;
      uint32_t halfH = (mLogicalHeight / 2u) & ~1u;
      if (OSDictionary *hidpiMode = createTimingDict (2u, halfW, halfH, false, true, 2u, 0u)) {
        timings->setObject (hidpiMode);
        hidpiMode->release ();
      }
      uint32_t scaledW = ((mLogicalWidth * 9u) / 16u) & ~1u;
      uint32_t scaledH = ((mLogicalHeight * 9u) / 16u) & ~1u;
      if ((scaledW > halfW) && (scaledW < mLogicalWidth) && (scaledH > halfH) && (scaledH < mLogicalHeight)) {
        if (OSDictionary *scaledMode = createTimingDict (3u, scaledW, scaledH, false, true, 2u, 0u)) {
          timings->setObject (scaledMode);
          scaledMode->release ();
        }
      }
      if (OSDictionary *virtNative = createTimingDict (4u, mLogicalWidth, mLogicalHeight, false, true, 2u, 0u)) {
        timings->setObject (virtNative);
        virtNative->release ();
      }

      setProperty ("IOGFlags", 4ULL, 32u);
      if (OSArray *scales = OSArray::withCapacity (4u)) {
        auto addScale = [&] (uint32_t bw, uint32_t bh) {
          uint8_t entry[12] = {
            (uint8_t)(bw >> 24),
            (uint8_t)(bw >> 16),
            (uint8_t)(bw >> 8),
            (uint8_t)bw,
            (uint8_t)(bh >> 24),
            (uint8_t)(bh >> 16),
            (uint8_t)(bh >> 8),
            (uint8_t)bh,
            0u,
            0u,
            0u,
            1u,
          };
          if (OSData *d = OSData::withBytes (entry, sizeof (entry))) {
            scales->setObject (d);
            d->release ();
          }
        };
        addScale (mLogicalWidth, mLogicalHeight);
        addScale ((mLogicalWidth * 9u) / 8u, (mLogicalHeight * 9u) / 8u);
        addScale ((mLogicalWidth * 4u) / 5u, (mLogicalHeight * 4u) / 5u);
        setProperty ("scale-resolutions", scales);
        scales->release ();
      }
    }
    setProperty ("TimingElements", timings);
    setProperty ("PreferredTimingElements", (preferred != nullptr) ? preferred : timings);
    if (preferred != nullptr) {
      preferred->release ();
    }
    timings->release ();
  }

  if (colorElements != nullptr) {
    colorElements->release ();
  }
}

bool
AcSimpleFb::start (IOService *provider)
{
  if (!IOService::start (provider)) {
    return false;
  }

  if (!OSCompareAndSwap (0, 1, &gSimpleFbActive)) {
    return false;
  }
  mOwnsSingleton = true;

  IOPlatformExpert *pe = getPlatform ();
  if (pe == nullptr) {
    IOLog ("AcSimpleFb: missing IOPlatformExpert\n");
    cleanupResources ();
    return false;
  }

  PE_Video video = {};
  if (pe->getConsoleInfo (&video) != kIOReturnSuccess) {
    IOLog ("AcSimpleFb: getConsoleInfo failed\n");
    cleanupResources ();
    return false;
  }

  if ((video.v_baseAddr == 0UL) || (video.v_width == 0UL) || (video.v_height == 0UL) ||
      (video.v_rowBytes < (video.v_width * 4UL))) {
    IOLog ("AcSimpleFb: invalid boot framebuffer base=0x%lx %lux%lu stride=%lu\n", video.v_baseAddr, video.v_width,
           video.v_height, video.v_rowBytes);
    cleanupResources ();
    return false;
  }

  mFbBase     = (uint64_t)video.v_baseAddr + (uint64_t)video.v_offset;
  mPhysWidth  = (uint32_t)video.v_width;
  mPhysHeight = (uint32_t)video.v_height;
  mPhysStride = (uint32_t)video.v_rowBytes;
  mRotation   = (uint32_t)(video.v_rotate & 3u) * 90u;
  mFbSize     = (((uint64_t)mPhysStride * (uint64_t)mPhysHeight) + 0xFFFULL) & ~0xFFFULL;

  if ((mRotation == 90u) || (mRotation == 270u)) {
    mLogicalWidth  = mPhysHeight;
    mLogicalHeight = mPhysWidth;
  } else {
    mLogicalWidth  = mPhysWidth;
    mLogicalHeight = mPhysHeight;
  }

  mLock         = IOLockAlloc ();
  mClientLock   = IOLockAlloc ();
  mSwapWaitLock = IOLockAlloc ();
  if ((mLock == nullptr) || (mClientLock == nullptr) || (mSwapWaitLock == nullptr)) {
    cleanupResources ();
    return false;
  }

  if (mFbBase >= 0xFFFF000000000000ULL) {
    mFbVirt = reinterpret_cast<uint8_t *> (mFbBase);
  } else {
    mFbDesc = IOMemoryDescriptor::withPhysicalAddress (mFbBase, mFbSize, kIODirectionInOut);
    if (mFbDesc == nullptr) {
      IOLog ("AcSimpleFb: failed to create FB descriptor phys=0x%llx size=0x%llx\n", (unsigned long long)mFbBase,
             (unsigned long long)mFbSize);
      cleanupResources ();
      return false;
    }
    mFbMap = mFbDesc->createMappingInTask (kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
    if (mFbMap == nullptr) {
      IOLog ("AcSimpleFb: failed to map boot framebuffer phys=0x%llx\n", (unsigned long long)mFbBase);
      cleanupResources ();
      return false;
    }
    mFbVirt = reinterpret_cast<uint8_t *> (mFbMap->getVirtualAddress ());
  }

  mShadowStride = ((mLogicalWidth * 4u) + 63u) & ~63u;
  mShadowSize   = (((uint64_t)mShadowStride * (uint64_t)mLogicalHeight) + 0xFFFULL) & ~0xFFFULL;
  mShadowDesc   = IOBufferMemoryDescriptor::withCapacity (mShadowSize, kIODirectionInOut);
  if (mShadowDesc == nullptr) {
    IOLog ("AcSimpleFb: failed to allocate %llu KiB shadow buffer\n", (unsigned long long)(mShadowSize >> 10));
    cleanupResources ();
    return false;
  }
  mShadowVirt = reinterpret_cast<uint8_t *> (mShadowDesc->getBytesNoCopy ());
  if ((mFbVirt == nullptr) || (mShadowVirt == nullptr)) {
    cleanupResources ();
    return false;
  }
  memset (mShadowVirt, 0, mShadowSize);

  mTileCols         = (mLogicalWidth + kTileSize - 1u) >> kTileShift;
  mTileRows         = (mLogicalHeight + kTileSize - 1u) >> kTileShift;
  uint32_t numTiles = mTileCols * mTileRows;
  mDirtyTiles       = reinterpret_cast<uint8_t *> (IOMalloc (numTiles));
  mTileGen          = reinterpret_cast<uint64_t *> (IOMalloc ((vm_size_t)numTiles * sizeof (uint64_t)));
  if ((mDirtyTiles == nullptr) || (mTileGen == nullptr)) {
    cleanupResources ();
    return false;
  }
  memset (mDirtyTiles, 0, numTiles);
  memset (mTileGen, 0, (size_t)numTiles * sizeof (uint64_t));
  mFrameGen       = 0ULL;
  mForceFullFlush = true;

  uint64_t ticks = 0;
  nanoseconds_to_absolutetime (16666666ULL, &ticks);
  if (ticks != 0ULL) {
    mRefreshTicks = ticks;
  }

  mWorkLoop = IOWorkLoop::workLoop ();
  if (mWorkLoop != nullptr) {
    mVsyncTimer = IOTimerEventSource::timerEventSource (this, &AcSimpleFb::vsyncTimerTrampoline);
    if (mVsyncTimer != nullptr) {
      if (mWorkLoop->addEventSource (mVsyncTimer) == kIOReturnSuccess) {
        mVsyncTimer->setTimeoutUS (kVsyncPeriodUs);
      } else {
        mVsyncTimer->release ();
        mVsyncTimer = nullptr;
      }
    }
  }

  publishDisplayProperties ();

  PMinit ();
  provider->joinPMtree (this);
  registerPowerDriver (this, gSimpleFbPowerStates, 2u);
  changePowerStateTo (1u);
  mPmInitialized = true;

  IOLog ("AcSimpleFb: started bootFb=0x%llx phys=%ux%u stride=%u rot=%u logical=%ux%u tiles=%ux%u\n",
         (unsigned long long)mFbBase, mPhysWidth, mPhysHeight, mPhysStride, mRotation, mLogicalWidth, mLogicalHeight,
         mTileCols, mTileRows);

  registerService ();
  return true;
}

void
AcSimpleFb::evictSurfaceMapSlot (CachedSurfaceMap &slot)
{
  if (slot.map != nullptr) {
    slot.map->release ();
    slot.map = nullptr;
  }
  if (slot.md != nullptr) {
    if (slot.prepared) {
      slot.md->complete (kIODirectionInOut);
      slot.prepared = false;
    }
    slot.md->release ();
    slot.md = nullptr;
  }
  slot.task     = nullptr;
  slot.sid      = 0u;
  slot.va       = nullptr;
  slot.lastUsed = 0ULL;
}

void
AcSimpleFb::flushSurfaceMapCache ()
{
  for (uint32_t i = 0u; i < kMaxCachedMaps; i++) {
    evictSurfaceMapSlot (mMapCache[i]);
  }
  mLastSingleSid        = 0u;
  mLastSingleLockSeed   = 0u;
  mLastSingleUnlockSeed = 0u;
}

void
AcSimpleFb::invalidateCachedSurface (task_t task, uint32_t sid)
{
  for (uint32_t i = 0u; i < kMaxCachedMaps; i++) {
    if ((mMapCache[i].sid == sid) && (mMapCache[i].task == task)) {
      evictSurfaceMapSlot (mMapCache[i]);
    }
  }
}

uint8_t *
AcSimpleFb::acquireCachedSurfaceVa (task_t task, uint32_t sid, IOMemoryDescriptor *md)
{
  if ((md == nullptr) || (sid == 0u)) {
    return nullptr;
  }

  uint32_t emptyIdx = kMaxCachedMaps;
  uint32_t lruIdx   = 0u;
  for (uint32_t i = 0u; i < kMaxCachedMaps; i++) {
    CachedSurfaceMap &slot = mMapCache[i];
    if ((slot.task == task) && (slot.sid == sid)) {
      if ((slot.md == md) && (slot.va != nullptr)) {
        slot.lastUsed = ++mMapCacheClock;
        return slot.va;
      }
      evictSurfaceMapSlot (slot);
      emptyIdx = i;
      break;
    }
    if ((slot.md == nullptr) && (emptyIdx == kMaxCachedMaps)) {
      emptyIdx = i;
    }
    if (slot.lastUsed < mMapCache[lruIdx].lastUsed) {
      lruIdx = i;
    }
  }

  uint32_t          idx  = (emptyIdx < kMaxCachedMaps) ? emptyIdx : lruIdx;
  CachedSurfaceMap &slot = mMapCache[idx];
  if (slot.md != nullptr) {
    evictSurfaceMapSlot (slot);
  }

  md->retain ();
  if (md->prepare (kIODirectionInOut) != kIOReturnSuccess) {
    md->release ();
    return nullptr;
  }

  IOMemoryMap *map = md->createMappingInTask (kernel_task, 0, kIOMapAnywhere);
  if (map == nullptr) {
    md->complete (kIODirectionInOut);
    md->release ();
    return nullptr;
  }

  uint8_t *va = reinterpret_cast<uint8_t *> (map->getVirtualAddress ());
  if (va == nullptr) {
    map->release ();
    md->complete (kIODirectionInOut);
    md->release ();
    return nullptr;
  }

  slot.task     = task;
  slot.sid      = sid;
  slot.md       = md;
  slot.map      = map;
  slot.va       = va;
  slot.lastUsed = ++mMapCacheClock;
  slot.prepared = true;
  return va;
}

void
AcSimpleFb::cleanupResources ()
{
  flushSurfaceMapCache ();
  if (mVsyncTimer != nullptr) {
    mVsyncTimer->cancelTimeout ();
    if (mWorkLoop != nullptr) {
      mWorkLoop->removeEventSource (mVsyncTimer);
    }
    mVsyncTimer->release ();
    mVsyncTimer = nullptr;
  }
  if (mWorkLoop != nullptr) {
    mWorkLoop->release ();
    mWorkLoop = nullptr;
  }
  if (mDefaultSurface != nullptr) {
    reinterpret_cast<IOSurface *> (mDefaultSurface)->release ();
    mDefaultSurface   = nullptr;
    mDefaultSurfaceId = 0u;
  }
  if (mSurfaceRoot != nullptr) {
    mSurfaceRoot->release ();
    mSurfaceRoot = nullptr;
  }
  if (mTileGen != nullptr) {
    IOFree (mTileGen, (vm_size_t)(mTileCols * mTileRows) * sizeof (uint64_t));
    mTileGen = nullptr;
  }
  if (mDirtyTiles != nullptr) {
    IOFree (mDirtyTiles, (vm_size_t)(mTileCols * mTileRows));
    mDirtyTiles = nullptr;
  }
  if (mShadowDesc != nullptr) {
    mShadowDesc->release ();
    mShadowDesc = nullptr;
    mShadowVirt = nullptr;
  }
  if (mFbMap != nullptr) {
    mFbMap->release ();
    mFbMap = nullptr;
  }
  if (mFbDesc != nullptr) {
    mFbDesc->release ();
    mFbDesc = nullptr;
  }
  mFbVirt = nullptr;
  if (mSwapWaitLock != nullptr) {
    IOLockFree (mSwapWaitLock);
    mSwapWaitLock = nullptr;
  }
  if (mClientLock != nullptr) {
    IOLockFree (mClientLock);
    mClientLock = nullptr;
  }
  if (mLock != nullptr) {
    IOLockFree (mLock);
    mLock = nullptr;
  }
  if (mOwnsSingleton) {
    mOwnsSingleton = false;
    (void)OSCompareAndSwap (1, 0, &gSimpleFbActive);
  }
}

void
AcSimpleFb::stop (IOService *provider)
{
  if (mPmInitialized) {
    PMstop ();
    mPmInitialized = false;
  }
  if (mVsyncTimer != nullptr) {
    mVsyncTimer->cancelTimeout ();
  }
  IOService::stop (provider);
}

void
AcSimpleFb::free ()
{
  cleanupResources ();
  IOService::free ();
}

IOReturn
AcSimpleFb::setProperties (OSObject *properties)
{
  (void)properties;
  return kIOReturnSuccess;
}

IOReturn
AcSimpleFb::setPowerState (unsigned long powerStateOrdinal, IOService *whatDevice)
{
  (void)whatDevice;
  bool on = (powerStateOrdinal != 0u);
  if (on != mPoweredOn) {
    notifyPowerChange (on);
  }
  return kIOPMAckImplied;
}

void
AcSimpleFb::vsyncTimerTrampoline (OSObject *owner, IOTimerEventSource *sender)
{
  (void)sender;
  if (AcSimpleFb *self = OSDynamicCast (AcSimpleFb, owner)) {
    self->onVsyncTick ();
  }
}

void
AcSimpleFb::onVsyncTick ()
{
  if (mVsyncTimer != nullptr) {
    mVsyncTimer->setTimeoutUS (kVsyncPeriodUs);
  }
  if ((mClientLock == nullptr) || !mPoweredOn) {
    return;
  }

  uint64_t nowAbs = 0;
  clock_get_uptime (&nowAbs);
  uint32_t swapId = mCompletedSwapId;

  IOLockLock (mClientLock);
  for (uint32_t i = 0; i < kMaxClients; i++) {
    if (mClients[i] != nullptr) {
      mClients[i]->deliverVsyncNotify (swapId, nowAbs, mRefreshTicks);
    }
  }
  IOLockUnlock (mClientLock);
}

void
AcSimpleFb::registerClient (IOMobileFramebufferSimpleUserClient *client)
{
  if ((mClientLock == nullptr) || (client == nullptr)) {
    return;
  }
  IOLockLock (mClientLock);
  for (uint32_t i = 0; i < kMaxClients; i++) {
    if (mClients[i] == nullptr) {
      mClients[i] = client;
      break;
    }
  }
  IOLockUnlock (mClientLock);
}

void
AcSimpleFb::unregisterClient (IOMobileFramebufferSimpleUserClient *client)
{
  if ((mClientLock == nullptr) || (client == nullptr)) {
    return;
  }
  bool anyRemaining = false;
  IOLockLock (mClientLock);
  for (uint32_t i = 0; i < kMaxClients; i++) {
    if (mClients[i] == client) {
      mClients[i] = nullptr;
    } else if (mClients[i] != nullptr) {
      anyRemaining = true;
    }
  }
  IOLockUnlock (mClientLock);

  if (!anyRemaining && (mLock != nullptr)) {
    IOLockLock (mLock);
    flushSurfaceMapCache ();
    IOLockUnlock (mLock);
  }
}

uint32_t
AcSimpleFb::allocNextSwapId ()
{
  return (uint32_t)OSIncrementAtomic (reinterpret_cast<volatile SInt32 *> (&mNextSwapId));
}

IOReturn
AcSimpleFb::getOrCreateDefaultSurface (task_t task, uint32_t reqW, uint32_t reqH, uint32_t *outSurfaceId)
{
  if (outSurfaceId == nullptr) {
    return kIOReturnBadArgument;
  }

  IOLockLock (mLock);
  if ((mDefaultSurface != nullptr) && (mDefaultSurfaceId != 0u)) {
    *outSurfaceId = mDefaultSurfaceId;
    IOLockUnlock (mLock);
    return kIOReturnSuccess;
  }
  IOLockUnlock (mLock);

  IOSurfaceRoot *root = FindIOSurfaceRoot ();
  if (root == nullptr) {
    return kIOReturnNotReady;
  }

  uint32_t w   = (reqW != 0u) ? reqW : mLogicalWidth;
  uint32_t h   = (reqH != 0u) ? reqH : mLogicalHeight;
  uint32_t bpr = ((w * 4u) + 63u) & ~63u;

  OSDictionary *props = OSDictionary::withCapacity (6u);
  if (props == nullptr) {
    root->release ();
    return kIOReturnNoMemory;
  }
  SetDictU32 (props, "IOSurfaceWidth", w);
  SetDictU32 (props, "IOSurfaceHeight", h);
  SetDictU32 (props, "IOSurfaceBytesPerElement", 4u);
  SetDictU32 (props, "IOSurfaceBytesPerRow", bpr);
  SetDictU32 (props, "IOSurfaceAllocSize", bpr * h);
  SetDictU32 (props, "IOSurfacePixelFormat", 0x42475241u); // 'BGRA'

  IOSurface *surf = root->createSurface (task, props);
  props->release ();
  root->release ();

  if (surf == nullptr) {
    return kIOReturnNoMemory;
  }

  uint32_t sid = surf->getSurfaceID ();
  IOLockLock (mLock);
  if (mDefaultSurface != nullptr) {
    reinterpret_cast<IOSurface *> (mDefaultSurface)->release ();
  }
  mDefaultSurface   = surf;
  mDefaultSurfaceId = sid;
  *outSurfaceId     = sid;
  IOLockUnlock (mLock);

  IOLog ("AcSimpleFb: created default IOSurface id=%u (%ux%u bpr=%u)\n", sid, w, h, bpr);
  return kIOReturnSuccess;
}

inline void
AcSimpleFb::markLogicalTileDirty (uint32_t lx, uint32_t ly)
{
  uint32_t tc = lx >> kTileShift;
  uint32_t tr = ly >> kTileShift;
  if ((tc < mTileCols) && (tr < mTileRows)) {
    uint32_t idx = tr * mTileCols + tc;
    if (mDirtyTiles[idx] == 0u) {
      mDirtyTiles[idx] = 1u;
      mDirtyTileCount++;
    }
    mTileGen[idx] = mFrameGen;
  }
}

void
AcSimpleFb::compositeLayerCpu (const uint8_t *srcPixels, uint32_t srcW, uint32_t srcH, uint32_t srcStride,
                               uint32_t srcFmt, int32_t srcX, int32_t srcY, int32_t srcRectW, int32_t srcRectH,
                               int32_t dstX, int32_t dstY, int32_t dstW, int32_t dstH, bool alphaBlend)
{
  if ((mShadowVirt == nullptr) || (mDirtyTiles == nullptr) || (mTileGen == nullptr) || (srcPixels == nullptr) ||
      (srcW == 0u) || (srcH == 0u) || (srcStride < 4u)) {
    return;
  }

  if ((srcRectW <= 0) || (srcRectH <= 0)) {
    srcX     = 0;
    srcY     = 0;
    srcRectW = (int32_t)srcW;
    srcRectH = (int32_t)srcH;
  }
  if ((dstW <= 0) || (dstH <= 0)) {
    dstX = 0;
    dstY = 0;
    dstW = (int32_t)mLogicalWidth;
    dstH = (int32_t)mLogicalHeight;
  }

  int32_t x0 = (dstX < 0) ? 0 : dstX;
  int32_t y0 = (dstY < 0) ? 0 : dstY;
  int32_t x1 = dstX + dstW;
  int32_t y1 = dstY + dstH;
  if (x1 > (int32_t)mLogicalWidth) {
    x1 = (int32_t)mLogicalWidth;
  }
  if (y1 > (int32_t)mLogicalHeight) {
    y1 = (int32_t)mLogicalHeight;
  }
  if ((x0 >= x1) || (y0 >= y1)) {
    return;
  }

  const bool     sameScale    = (srcRectW == dstW) && (srcRectH == dstH);
  const bool     isBgra       = (srcFmt != 0x52474241u) && (srcFmt != 0x41424752u);
  const uint32_t shadowPitch4 = mShadowStride >> 2;
  uint32_t      *dst32        = reinterpret_cast<uint32_t *> (mShadowVirt);

  // Ensure CPU D-cache sees fresh DRAM written by non-coherent GPU DMA while preserving any
  // CPU-drawn dirty lines (such as software cursor overlays) via clean-and-invalidate.
  int32_t syMin = sameScale ? (srcY + (y0 - dstY)) : (srcY + (int32_t)(((int64_t)(y0 - dstY) * srcRectH) / dstH));
  int32_t syMax =
    sameScale ? (srcY + (y1 - 1 - dstY)) : (srcY + (int32_t)(((int64_t)(y1 - 1 - dstY) * srcRectH) / dstH));
  if (syMin > syMax) {
    int32_t tmp = syMin;
    syMin       = syMax;
    syMax       = tmp;
  }
  if (syMin < 0) {
    syMin = 0;
  }
  if (syMax >= (int32_t)srcH) {
    syMax = (int32_t)srcH - 1;
  }
  if (syMin <= syMax) {
    size_t invBytes = (size_t)(uint32_t)(syMax - syMin + 1) * (size_t)srcStride;
    CleanAndInvalidateCpuCacheRange (srcPixels + (uint64_t)(uint32_t)syMin * srcStride, invBytes);
  }

  // Fast path: 1:1 opaque BGRA sequential diff into linear (unrotated) cached shadow buffer.
  // Works identically for all display rotations (0/90/180/270) because rotation happens
  // exclusively on dirty 16x16 tiles during flushDirtyTilesToFb().
  if (sameScale && !alphaBlend && isBgra && (srcX >= 0) && (srcY >= 0)) {
    uint32_t copyW = (uint32_t)(x1 - x0);
    if (((uint32_t)srcX + (uint32_t)(x0 - dstX) + copyW) <= srcW) {
      const int32_t  srcXOff  = srcX + (x0 - dstX);
      const int32_t  xAlign0  = (x0 + (int32_t)(kTileSize - 1u)) & ~(int32_t)(kTileSize - 1u);
      const int32_t  xAlign1  = x1 & ~(int32_t)(kTileSize - 1u);
      const uint32_t tcAlign0 = (uint32_t)xAlign0 >> kTileShift;
      const uint32_t tcAlign1 = (uint32_t)xAlign1 >> kTileShift;
      const uint64_t frameGen = mFrameGen;

      for (int32_t y = y0; y < y1; y++) {
        int32_t sy = srcY + (y - dstY);
        if ((sy < 0) || (sy >= (int32_t)srcH)) {
          continue;
        }
        const uint32_t *srow     = reinterpret_cast<const uint32_t *> (srcPixels + (uint64_t)sy * srcStride) + srcXOff;
        uint32_t       *drow     = dst32 + (uint64_t)(uint32_t)y * shadowPitch4 + x0;
        uint32_t        tr       = (uint32_t)y >> kTileShift;
        uint8_t        *rowDirty = mDirtyTiles + tr * mTileCols;
        uint64_t       *rowGen   = mTileGen + tr * mTileCols;

        // Leading partial tile if x0 is not 16-pixel aligned.
        if (x0 < xAlign0) {
          int32_t segEnd = (xAlign0 < x1) ? xAlign0 : x1;
          size_t  bytes  = (size_t)(segEnd - x0) * 4u;
          if (memcmp (drow, srow, bytes) != 0) {
            memcpy (drow, srow, bytes);
            markLogicalTileDirty ((uint32_t)x0, (uint32_t)y);
          }
        }

        // Main aligned 16-pixel (64-byte cache line) sequential scan.
        if (tcAlign0 < tcAlign1) {
          const uint32_t *sp      = srow + (xAlign0 - x0);
          uint32_t       *dp      = drow + (xAlign0 - x0);
          bool            aligned = (((uintptr_t)sp & 7u) == 0u) && (((uintptr_t)dp & 7u) == 0u);
          if (aligned) {
            const uint64_t *s64 = reinterpret_cast<const uint64_t *> (sp);
            uint64_t       *d64 = reinterpret_cast<uint64_t *> (dp);
            for (uint32_t tc = tcAlign0; tc < tcAlign1; tc++, s64 += 8, d64 += 8) {
              __builtin_prefetch (s64 + 32, 0, 0);
              __builtin_prefetch (d64 + 32, 0, 1);
              uint64_t diff = (s64[0] ^ d64[0]) | (s64[1] ^ d64[1]) | (s64[2] ^ d64[2]) | (s64[3] ^ d64[3]) |
                              (s64[4] ^ d64[4]) | (s64[5] ^ d64[5]) | (s64[6] ^ d64[6]) | (s64[7] ^ d64[7]);
              if (__builtin_expect (diff != 0ULL, 0)) {
                d64[0] = s64[0];
                d64[1] = s64[1];
                d64[2] = s64[2];
                d64[3] = s64[3];
                d64[4] = s64[4];
                d64[5] = s64[5];
                d64[6] = s64[6];
                d64[7] = s64[7];
                if (rowDirty[tc] == 0u) {
                  rowDirty[tc] = 1u;
                  mDirtyTileCount++;
                }
                rowGen[tc] = frameGen;
              }
            }
          } else {
            for (uint32_t tc = tcAlign0; tc < tcAlign1; tc++, sp += kTileSize, dp += kTileSize) {
              if (memcmp (dp, sp, kTileSize * 4u) != 0) {
                memcpy (dp, sp, kTileSize * 4u);
                if (rowDirty[tc] == 0u) {
                  rowDirty[tc] = 1u;
                  mDirtyTileCount++;
                }
                rowGen[tc] = frameGen;
              }
            }
          }
        }

        // Trailing partial tile if x1 is not 16-pixel aligned.
        if ((xAlign1 < x1) && (xAlign1 >= xAlign0)) {
          size_t  bytes = (size_t)(x1 - xAlign1) * 4u;
          int32_t off   = xAlign1 - x0;
          if (memcmp (drow + off, srow + off, bytes) != 0) {
            memcpy (drow + off, srow + off, bytes);
            markLogicalTileDirty ((uint32_t)xAlign1, (uint32_t)y);
          }
        }
      }
      return;
    }
  }

  // General path: scaling, format swap, and SRC_OVER alpha blending into linear shadow buffer.
  for (int32_t y = y0; y < y1; y++) {
    int32_t sy = sameScale ? (srcY + (y - dstY)) : (srcY + (int32_t)(((int64_t)(y - dstY) * srcRectH) / dstH));
    if ((sy < 0) || (sy >= (int32_t)srcH)) {
      continue;
    }
    const uint32_t *srow = reinterpret_cast<const uint32_t *> (srcPixels + (uint64_t)sy * srcStride);
    uint32_t       *drow = dst32 + (uint64_t)(uint32_t)y * shadowPitch4;
    for (int32_t x = x0; x < x1; x++) {
      int32_t sx = sameScale ? (srcX + (x - dstX)) : (srcX + (int32_t)(((int64_t)(x - dstX) * srcRectW) / dstW));
      if ((sx < 0) || (sx >= (int32_t)srcW)) {
        continue;
      }

      uint32_t  px      = isBgra ? srow[sx] : ConvertPixelToBgra (srow[sx], srcFmt);
      uint32_t *dstCell = &drow[x];
      uint32_t  outPx   = *dstCell;
      if (!alphaBlend) {
        outPx = px;
      } else {
        uint32_t sa = px >> 24;
        if (sa == 255u) {
          outPx = px;
        } else if (sa != 0u) {
          outPx = BlendPremulSrcOver (*dstCell, px);
        }
      }
      if (outPx != *dstCell) {
        *dstCell = outPx;
        markLogicalTileDirty ((uint32_t)x, (uint32_t)y);
      }
    }
  }
}

void
AcSimpleFb::flushLogicalTileRotated (uint32_t tc, uint32_t tr)
{
  const uint32_t lx0 = tc << kTileShift;
  const uint32_t ly0 = tr << kTileShift;
  uint32_t       lx1 = lx0 + kTileSize;
  uint32_t       ly1 = ly0 + kTileSize;
  if (lx1 > mLogicalWidth) {
    lx1 = mLogicalWidth;
  }
  if (ly1 > mLogicalHeight) {
    ly1 = mLogicalHeight;
  }
  const uint32_t w = lx1 - lx0;
  const uint32_t h = ly1 - ly0;
  if ((w == 0u) || (h == 0u)) {
    return;
  }

  // L1-resident 1 KiB tile transpose buffer for contiguous write-combining bursts to bootFb.
  alignas (64) uint32_t tileBuf[kTileSize][kTileSize];
  const uint32_t        shadowPitch4 = mShadowStride >> 2;
  const uint32_t       *shadow32     = reinterpret_cast<const uint32_t *> (mShadowVirt);

  if (mRotation == 90u) {
    for (uint32_t dy = 0u; dy < h; dy++) {
      const uint32_t *srow = shadow32 + (uint64_t)(ly0 + dy) * shadowPitch4 + lx0;
      uint32_t        col  = h - 1u - dy;
      for (uint32_t dx = 0u; dx < w; dx++) {
        tileBuf[dx][col] = srow[dx];
      }
    }
    uint32_t pxXBase  = mPhysWidth - ly1;
    size_t   rowBytes = (size_t)h * 4u;
    for (uint32_t dx = 0u; dx < w; dx++) {
      uint64_t fbOff = (uint64_t)(lx0 + dx) * mPhysStride + (uint64_t)pxXBase * 4u;
      memcpy (mFbVirt + fbOff, tileBuf[dx], rowBytes);
    }
  } else if (mRotation == 270u) {
    for (uint32_t dy = 0u; dy < h; dy++) {
      const uint32_t *srow = shadow32 + (uint64_t)(ly0 + dy) * shadowPitch4 + lx0;
      for (uint32_t dx = 0u; dx < w; dx++) {
        tileBuf[w - 1u - dx][dy] = srow[dx];
      }
    }
    uint32_t pxYBase  = mPhysHeight - lx1;
    size_t   rowBytes = (size_t)h * 4u;
    for (uint32_t r = 0u; r < w; r++) {
      uint64_t fbOff = (uint64_t)(pxYBase + r) * mPhysStride + (uint64_t)ly0 * 4u;
      memcpy (mFbVirt + fbOff, tileBuf[r], rowBytes);
    }
  } else if (mRotation == 180u) {
    for (uint32_t dy = 0u; dy < h; dy++) {
      const uint32_t *srow = shadow32 + (uint64_t)(ly0 + dy) * shadowPitch4 + lx0;
      uint32_t       *drow = tileBuf[h - 1u - dy];
      for (uint32_t dx = 0u; dx < w; dx++) {
        drow[w - 1u - dx] = srow[dx];
      }
    }
    uint32_t pxXBase  = mPhysWidth - lx1;
    uint32_t pxYBase  = mPhysHeight - ly1;
    size_t   rowBytes = (size_t)w * 4u;
    for (uint32_t r = 0u; r < h; r++) {
      uint64_t fbOff = (uint64_t)(pxYBase + r) * mPhysStride + (uint64_t)pxXBase * 4u;
      memcpy (mFbVirt + fbOff, tileBuf[r], rowBytes);
    }
  }
}

uint32_t
AcSimpleFb::flushDirtyTilesToFb ()
{
  if ((mFbVirt == nullptr) || (mShadowVirt == nullptr) || (mDirtyTiles == nullptr)) {
    return 0u;
  }

  const uint32_t totalTiles = mTileCols * mTileRows;
  if (mForceFullFlush) {
    if (mRotation == 0u) {
      if (mShadowStride == mPhysStride) {
        memcpy (mFbVirt, mShadowVirt, (size_t)mPhysStride * mPhysHeight);
      } else {
        size_t rowBytes = (size_t)mLogicalWidth * 4u;
        for (uint32_t y = 0u; y < mLogicalHeight; y++) {
          memcpy (mFbVirt + (uint64_t)y * mPhysStride, mShadowVirt + (uint64_t)y * mShadowStride, rowBytes);
        }
      }
    } else {
      for (uint32_t tr = 0u; tr < mTileRows; tr++) {
        for (uint32_t tc = 0u; tc < mTileCols; tc++) {
          flushLogicalTileRotated (tc, tr);
        }
      }
    }
    __asm__ volatile ("dsb sy" ::: "memory");
    memset (mDirtyTiles, 0, totalTiles);
    mDirtyTileCount = 0u;
    mForceFullFlush = false;
    return totalTiles;
  }

  if (mDirtyTileCount == 0u) {
    return 0u;
  }

  uint32_t flushed = 0u;
  if (mRotation == 0u) {
    for (uint32_t tr = 0u; tr < mTileRows; tr++) {
      uint8_t *rowFlags = mDirtyTiles + (tr * mTileCols);
      uint32_t ly0      = tr << kTileShift;
      uint32_t ly1      = ly0 + kTileSize;
      if (ly1 > mLogicalHeight) {
        ly1 = mLogicalHeight;
      }

      uint32_t tc = 0u;
      while (tc < mTileCols) {
        if (rowFlags[tc] == 0u) {
          tc++;
          continue;
        }
        uint32_t tcStart = tc;
        while ((tc < mTileCols) && (rowFlags[tc] != 0u)) {
          rowFlags[tc] = 0u;
          flushed++;
          tc++;
        }
        uint32_t lx0 = tcStart << kTileShift;
        uint32_t lx1 = tc << kTileShift;
        if (lx1 > mLogicalWidth) {
          lx1 = mLogicalWidth;
        }
        size_t bytes = (size_t)(lx1 - lx0) * 4u;
        size_t xOff  = (size_t)lx0 * 4u;
        for (uint32_t ly = ly0; ly < ly1; ly++) {
          memcpy (mFbVirt + (uint64_t)ly * mPhysStride + xOff, mShadowVirt + (uint64_t)ly * mShadowStride + xOff,
                  bytes);
        }
      }
    }
  } else {
    for (uint32_t tr = 0u; tr < mTileRows; tr++) {
      uint8_t *rowFlags = mDirtyTiles + (tr * mTileCols);
      for (uint32_t tc = 0u; tc < mTileCols; tc++) {
        if (rowFlags[tc] != 0u) {
          rowFlags[tc] = 0u;
          flushLogicalTileRotated (tc, tr);
          flushed++;
        }
      }
    }
  }

  __asm__ volatile ("dsb sy" ::: "memory");
  mDirtyTileCount = 0u;
  return flushed;
}

uint32_t
AcSimpleFb::syncIdleSwapchainSurfaces (task_t task, uint32_t activeSid, uint32_t activeFmt)
{
  if ((mSurfaceRoot == nullptr) || (mShadowVirt == nullptr) || (mTileGen == nullptr) || (activeSid == 0u)) {
    return 0u;
  }

  // Record or update the just-presented swapchain surface slot.
  uint32_t activeIdx = kMaxSwapchainSlots;
  uint32_t emptyIdx  = kMaxSwapchainSlots;
  uint32_t oldestIdx = 0u;
  for (uint32_t i = 0u; i < kMaxSwapchainSlots; i++) {
    if (mSwapchain[i].sid == activeSid) {
      activeIdx = i;
      break;
    }
    if ((mSwapchain[i].sid == 0u) && (emptyIdx == kMaxSwapchainSlots)) {
      emptyIdx = i;
    }
    if (mSwapchain[i].syncedGen < mSwapchain[oldestIdx].syncedGen) {
      oldestIdx = i;
    }
  }
  uint32_t targetIdx =
    (activeIdx < kMaxSwapchainSlots) ? activeIdx : ((emptyIdx < kMaxSwapchainSlots) ? emptyIdx : oldestIdx);
  mSwapchain[targetIdx].sid       = activeSid;
  mSwapchain[targetIdx].width     = mLogicalWidth;
  mSwapchain[targetIdx].height    = mLogicalHeight;
  mSwapchain[targetIdx].format    = activeFmt;
  mSwapchain[targetIdx].syncedGen = mFrameGen;

  IOSurfaceRoot *surfRoot   = reinterpret_cast<IOSurfaceRoot *> (mSurfaceRoot);
  uint32_t       totalSyncs = 0u;
  const uint32_t numTiles   = mTileCols * mTileRows;

  // Software compositors skip cross-page copy_forward between swapchain surfaces.
  // Propagate only tiles modified since each idle swapchain page's last sync generation.
  for (uint32_t i = 0u; i < kMaxSwapchainSlots; i++) {
    SwapchainSlot &slot = mSwapchain[i];
    if ((slot.sid == 0u) || (slot.sid == activeSid)) {
      continue;
    }
    if ((slot.width != mLogicalWidth) || (slot.height != mLogicalHeight) || (slot.format != activeFmt)) {
      continue;
    }
    if (slot.syncedGen >= mFrameGen) {
      continue;
    }

    uint64_t sinceGen   = slot.syncedGen;
    bool     hasPending = false;
    for (uint32_t idx = 0u; idx < numTiles; idx++) {
      if (mTileGen[idx] > sinceGen) {
        hasPending = true;
        break;
      }
    }
    if (!hasPending) {
      slot.syncedGen = mFrameGen;
      continue;
    }

    IOSurface *dstSurf = surfRoot->lookupSurface (slot.sid, task);
    if (dstSurf == nullptr) {
      invalidateCachedSurface (task, slot.sid);
      slot.sid       = 0u;
      slot.syncedGen = 0ULL;
      continue;
    }

    uint32_t            dw   = dstSurf->getWidth ();
    uint32_t            dh   = dstSurf->getHeight ();
    uint32_t            dbpr = dstSurf->getBytesPerRow ();
    uint32_t            dfmt = dstSurf->getPixelFormat ();
    IOMemoryDescriptor *md   = dstSurf->getMemoryDescriptor ();

    if ((md != nullptr) && (dw == mLogicalWidth) && (dh == mLogicalHeight) && (dfmt == activeFmt) &&
        (dbpr >= (mLogicalWidth * 4u))) {
      uint8_t *dstVa = acquireCachedSurfaceVa (task, slot.sid, md);
      if (dstVa != nullptr) {
        for (uint32_t tr = 0u; tr < mTileRows; tr++) {
          const uint64_t *rowGen = mTileGen + tr * mTileCols;
          uint32_t        ly0    = tr << kTileShift;
          uint32_t        ly1    = ly0 + kTileSize;
          if (ly1 > mLogicalHeight) {
            ly1 = mLogicalHeight;
          }
          uint32_t tc = 0u;
          while (tc < mTileCols) {
            if (rowGen[tc] <= sinceGen) {
              tc++;
              continue;
            }
            uint32_t tcStart = tc;
            while ((tc < mTileCols) && (rowGen[tc] > sinceGen)) {
              totalSyncs++;
              tc++;
            }
            uint32_t lx0 = tcStart << kTileShift;
            uint32_t lx1 = tc << kTileShift;
            if (lx1 > mLogicalWidth) {
              lx1 = mLogicalWidth;
            }
            size_t bytes = (size_t)(lx1 - lx0) * 4u;
            size_t xOff  = (size_t)lx0 * 4u;
            for (uint32_t ly = ly0; ly < ly1; ly++) {
              uint8_t *dstRow = dstVa + (uint64_t)ly * dbpr + xOff;
              memcpy (dstRow, mShadowVirt + (uint64_t)ly * mShadowStride + xOff, bytes);
              CleanCpuCacheLinesNoBarrier (dstRow, bytes);
            }
          }
        }
        __asm__ volatile ("dsb sy" ::: "memory");
        slot.syncedGen = mFrameGen;
      }
    } else {
      invalidateCachedSurface (task, slot.sid);
      slot.sid       = 0u;
      slot.syncedGen = 0ULL;
    }

    dstSurf->release ();
  }

  return totalSyncs;
}

IOReturn
AcSimpleFb::submitSwap (task_t task, const uint8_t *swapRec, uint32_t swapRecSize)
{
  if ((swapRec == nullptr) || (swapRecSize < kIomfbSwapRecSize)) {
    return kIOReturnBadArgument;
  }

  uint32_t swapId    = 0;
  uint32_t layerMask = 0;
  memcpy (&swapId, swapRec + kIomfbOffSwapId, sizeof (swapId));
  memcpy (&layerMask, swapRec + kIomfbOffLayerMask, sizeof (layerMask));

  uint32_t surfaceIds[4] = {};
  memcpy (surfaceIds, swapRec + kIomfbOffSurfaceIds, sizeof (surfaceIds));

  int32_t srcRects[4][4] = {};
  int32_t dstRects[4][4] = {};
  memcpy (srcRects, swapRec + kIomfbOffSrcRects, sizeof (srcRects));
  memcpy (dstRects, swapRec + kIomfbOffDstRects, sizeof (dstRects));

  uint32_t swapRelPort      = 0;
  uint64_t swapRelVal       = 0;
  uint32_t layerRelPorts[4] = {};
  uint64_t layerRelVals[4]  = {};
  memcpy (&swapRelPort, swapRec + kIomfbOffSwapRelPort, sizeof (swapRelPort));
  memcpy (&swapRelVal, swapRec + kIomfbOffSwapRelVal, sizeof (swapRelVal));
  memcpy (layerRelPorts, swapRec + kIomfbOffLayerRelPorts, sizeof (layerRelPorts));
  memcpy (layerRelVals, swapRec + kIomfbOffLayerRelVals, sizeof (layerRelVals));

  uint32_t submitNum = (uint32_t)OSIncrementAtomic (reinterpret_cast<volatile SInt32 *> (&mSwapSubmitCount));
  uint64_t tStartAbs = 0;
  clock_get_uptime (&tStartAbs);

  IOLockLock (mLock);
  if (mSurfaceRoot == nullptr) {
    IOLockUnlock (mLock);
    IOSurfaceRoot *sr = FindIOSurfaceRoot ();
    IOLockLock (mLock);
    if ((sr != nullptr) && (mSurfaceRoot == nullptr)) {
      mSurfaceRoot = sr;
    } else if (sr != nullptr) {
      sr->release ();
    }
  }
  IOSurfaceRoot *surfRoot = reinterpret_cast<IOSurfaceRoot *> (mSurfaceRoot);
  if (surfRoot == nullptr) {
    IOLockUnlock (mLock);
    return kIOReturnNotReady;
  }
  surfRoot->retain ();

  uint32_t activeLayerCount = 0u;
  uint32_t firstLayerIdx    = 0u;
  bool     foundFirstLayer  = false;
  for (uint32_t l = 0; l < 4u; l++) {
    if ((((layerMask >> l) & 1u) != 0u) && (surfaceIds[l] != 0u)) {
      activeLayerCount++;
      if (!foundFirstLayer) {
        firstLayerIdx   = l;
        foundFirstLayer = true;
      }
    }
  }

  bool baseCoversScreen =
    foundFirstLayer && (((dstRects[firstLayerIdx][2] <= 0) || (dstRects[firstLayerIdx][3] <= 0)) ||
                        ((dstRects[firstLayerIdx][0] <= 0) && (dstRects[firstLayerIdx][1] <= 0) &&
                         ((dstRects[firstLayerIdx][0] + dstRects[firstLayerIdx][2]) >= (int32_t)mLogicalWidth) &&
                         ((dstRects[firstLayerIdx][1] + dstRects[firstLayerIdx][3]) >= (int32_t)mLogicalHeight)));

  bool overlayExplicitlyCleared = mOverlayValid && (((layerMask >> mOverlayLayerIdx) & 1u) != 0u) &&
                                  ((surfaceIds[mOverlayLayerIdx] == 0u) || (dstRects[mOverlayLayerIdx][2] <= 0) ||
                                   (dstRects[mOverlayLayerIdx][3] <= 0));
  bool overlayReplacedByBase    = mOverlayValid && baseCoversScreen && (mOverlayLayerIdx == firstLayerIdx);
  if (overlayExplicitlyCleared || overlayReplacedByBase) {
    mOverlayValid     = false;
    mOverlaySurfaceId = 0u;
  }

  bool     drewAnyLayer      = false;
  bool     baseLayerDrawn    = false;
  bool     primaryFullScreen = false;
  uint32_t primarySid        = (mBaseSurfaceId != 0u) ? mBaseSurfaceId : mDisplayedSurfaceId;
  uint32_t primaryFmt        = 0u;
  bool     newOverlayValid   = false;
  int32_t  newOverlayRect[4] = {};

  if ((activeLayerCount > 0u) || (overlayExplicitlyCleared && mPrevOverlayValid)) {
    mFrameGen++;
  }

  // Restore previous overlay/cursor bounding box from the clean desktop base surface before
  // compositing an overlay-only (partial) swap so moving or hiding a cursor leaves zero trails.
  if (!baseCoversScreen && mPrevOverlayValid && (mBaseSurfaceId != 0u)) {
    int32_t rx0 = mPrevOverlayRect[0];
    int32_t ry0 = mPrevOverlayRect[1];
    int32_t rx1 = mPrevOverlayRect[2];
    int32_t ry1 = mPrevOverlayRect[3];
    if ((rx1 > rx0) && (ry1 > ry0)) {
      IOSurface *baseSurf = surfRoot->lookupSurface (mBaseSurfaceId, task);
      if (baseSurf != nullptr) {
        uint32_t            bw   = baseSurf->getWidth ();
        uint32_t            bh   = baseSurf->getHeight ();
        uint32_t            bbpr = baseSurf->getBytesPerRow ();
        uint32_t            bfmt = baseSurf->getPixelFormat ();
        IOMemoryDescriptor *bmd  = baseSurf->getMemoryDescriptor ();
        if ((bmd != nullptr) && (bw > 0u) && (bh > 0u)) {
          const uint8_t *baseVa = acquireCachedSurfaceVa (task, mBaseSurfaceId, bmd);
          if (baseVa != nullptr) {
            int32_t bdw = (mBaseDstRect[2] > 0) ? mBaseDstRect[2] : (int32_t)mLogicalWidth;
            int32_t bdh = (mBaseDstRect[3] > 0) ? mBaseDstRect[3] : (int32_t)mLogicalHeight;
            int32_t bdx = (mBaseDstRect[2] > 0) ? mBaseDstRect[0] : 0;
            int32_t bdy = (mBaseDstRect[3] > 0) ? mBaseDstRect[1] : 0;
            int32_t bsw = (mBaseSrcRect[2] > 0) ? mBaseSrcRect[2] : (int32_t)bw;
            int32_t bsh = (mBaseSrcRect[3] > 0) ? mBaseSrcRect[3] : (int32_t)bh;
            int32_t bsx = (mBaseSrcRect[2] > 0) ? mBaseSrcRect[0] : 0;
            int32_t bsy = (mBaseSrcRect[3] > 0) ? mBaseSrcRect[1] : 0;

            int32_t rw  = rx1 - rx0;
            int32_t rh  = ry1 - ry0;
            int32_t rsx = bsx + (int32_t)(((int64_t)(rx0 - bdx) * bsw) / bdw);
            int32_t rsy = bsy + (int32_t)(((int64_t)(ry0 - bdy) * bsh) / bdh);
            int32_t rsw = (int32_t)(((int64_t)rw * bsw) / bdw);
            int32_t rsh = (int32_t)(((int64_t)rh * bsh) / bdh);
            if (rsw < 1) {
              rsw = 1;
            }
            if (rsh < 1) {
              rsh = 1;
            }
            compositeLayerCpu (baseVa, bw, bh, bbpr, bfmt, rsx, rsy, rsw, rsh, rx0, ry0, rw, rh, false);
            drewAnyLayer = true;
          }
        }
        baseSurf->release ();
      }
    }
    mPrevOverlayValid = false;
  }

  for (uint32_t layer = 0; layer < 4u; layer++) {
    if (((layerMask >> layer) & 1u) == 0u) {
      continue;
    }
    uint32_t sid = surfaceIds[layer];
    if (sid == 0u) {
      continue;
    }

    IOSurface *surf = surfRoot->lookupSurface (sid, task);
    if (surf == nullptr) {
      if (submitNum < 12u) {
        IOLog ("AcSimpleFb: swap#%u layer=%u sid=%u lookupSurface failed\n", swapId, layer, sid);
      }
      continue;
    }

    uint32_t            sw         = surf->getWidth ();
    uint32_t            sh         = surf->getHeight ();
    uint32_t            sbpr       = surf->getBytesPerRow ();
    uint32_t            sfmt       = surf->getPixelFormat ();
    uint32_t            lockSeed   = surf->getLockSeed ();
    uint32_t            unlockSeed = surf->getUnlockSeed ();
    IOMemoryDescriptor *md         = surf->getMemoryDescriptor ();

    int32_t sx  = srcRects[layer][0];
    int32_t sy  = srcRects[layer][1];
    int32_t srw = srcRects[layer][2];
    int32_t srh = srcRects[layer][3];
    if ((srw > 65535) || (srh > 65535) || (sx > 65535) || (sy > 65535)) {
      sx >>= 16;
      sy >>= 16;
      srw >>= 16;
      srh >>= 16;
    }
    int32_t dx = dstRects[layer][0];
    int32_t dy = dstRects[layer][1];
    int32_t dw = dstRects[layer][2];
    int32_t dh = dstRects[layer][3];

    if (submitNum < 12u) {
      IOLog ("AcSimpleFb: swap#%u L%u/%u sid=%u %ux%u bpr=%u fmt=0x%08x cm=%u seed=%u/%u src=(%d,%d,%d,%d) "
             "dst=(%d,%d,%d,%d)\n",
             swapId, layer, activeLayerCount, sid, sw, sh, sbpr, sfmt, surf->getCacheMode (), lockSeed, unlockSeed, sx,
             sy, srw, srh, dx, dy, dw, dh);
    }

    bool skipUnchangedSingle =
      (activeLayerCount == 1u) && baseCoversScreen && !mForceFullFlush && !mPrevOverlayValid && !mOverlayValid &&
      (sid == mLastSingleSid) && (lockSeed != 0u) && (unlockSeed != 0u) && (lockSeed == unlockSeed) &&
      (lockSeed == mLastSingleLockSeed) && (unlockSeed == mLastSingleUnlockSeed) && (sx == mLastSingleRects[0]) &&
      (sy == mLastSingleRects[1]) && (srw == mLastSingleRects[2]) && (srh == mLastSingleRects[3]) &&
      (dx == mLastSingleRects[4]) && (dy == mLastSingleRects[5]) && (dw == mLastSingleRects[6]) &&
      (dh == mLastSingleRects[7]);

    if (skipUnchangedSingle) {
      drewAnyLayer = true;
      primarySid   = sid;
      primaryFmt   = sfmt;
    } else if ((md != nullptr) && (sw > 0u) && (sh > 0u)) {
      const uint8_t *srcVa = acquireCachedSurfaceVa (task, sid, md);
      if (srcVa != nullptr) {
        bool isOverlay  = !baseCoversScreen || (layer != firstLayerIdx);
        bool alphaBlend = isOverlay;
        compositeLayerCpu (srcVa, sw, sh, sbpr, sfmt, sx, sy, srw, srh, dx, dy, dw, dh, alphaBlend);
        drewAnyLayer = true;
        if (!isOverlay) {
          baseLayerDrawn  = true;
          primarySid      = sid;
          primaryFmt      = sfmt;
          mBaseSurfaceId  = sid;
          mBaseSrcRect[0] = sx;
          mBaseSrcRect[1] = sy;
          mBaseSrcRect[2] = srw;
          mBaseSrcRect[3] = srh;
          mBaseDstRect[0] = dx;
          mBaseDstRect[1] = dy;
          mBaseDstRect[2] = dw;
          mBaseDstRect[3] = dh;
          bool isBgra     = (sfmt != 0x52474241u) && (sfmt != 0x41424752u);
          primaryFullScreen =
            isBgra && (sw == mLogicalWidth) && (sh == mLogicalHeight) && (sbpr >= (mLogicalWidth * 4u));
          if (activeLayerCount == 1u) {
            mLastSingleSid        = sid;
            mLastSingleLockSeed   = lockSeed;
            mLastSingleUnlockSeed = unlockSeed;
            mLastSingleRects[0]   = sx;
            mLastSingleRects[1]   = sy;
            mLastSingleRects[2]   = srw;
            mLastSingleRects[3]   = srh;
            mLastSingleRects[4]   = dx;
            mLastSingleRects[5]   = dy;
            mLastSingleRects[6]   = dw;
            mLastSingleRects[7]   = dh;
          } else {
            mLastSingleSid = 0u;
          }
        } else {
          mOverlayValid      = true;
          mOverlayLayerIdx   = layer;
          mOverlaySurfaceId  = sid;
          mOverlaySrcRect[0] = sx;
          mOverlaySrcRect[1] = sy;
          mOverlaySrcRect[2] = srw;
          mOverlaySrcRect[3] = srh;
          mOverlayDstRect[0] = dx;
          mOverlayDstRect[1] = dy;
          mOverlayDstRect[2] = dw;
          mOverlayDstRect[3] = dh;

          int32_t ox0 = (dw > 0) ? dx : 0;
          int32_t oy0 = (dh > 0) ? dy : 0;
          int32_t ox1 = (dw > 0) ? (dx + dw) : (int32_t)mLogicalWidth;
          int32_t oy1 = (dh > 0) ? (dy + dh) : (int32_t)mLogicalHeight;
          if (ox0 < 0) {
            ox0 = 0;
          }
          if (oy0 < 0) {
            oy0 = 0;
          }
          if (ox1 > (int32_t)mLogicalWidth) {
            ox1 = (int32_t)mLogicalWidth;
          }
          if (oy1 > (int32_t)mLogicalHeight) {
            oy1 = (int32_t)mLogicalHeight;
          }
          if ((ox1 > ox0) && (oy1 > oy0)) {
            if (!newOverlayValid) {
              newOverlayRect[0] = ox0;
              newOverlayRect[1] = oy0;
              newOverlayRect[2] = ox1;
              newOverlayRect[3] = oy1;
              newOverlayValid   = true;
            } else {
              if (ox0 < newOverlayRect[0]) {
                newOverlayRect[0] = ox0;
              }
              if (oy0 < newOverlayRect[1]) {
                newOverlayRect[1] = oy0;
              }
              if (ox1 > newOverlayRect[2]) {
                newOverlayRect[2] = ox1;
              }
              if (oy1 > newOverlayRect[3]) {
                newOverlayRect[3] = oy1;
              }
            }
          }
        }
      }
    }

    surf->release ();
  }

  bool     acquireScreen = false;
  uint32_t flushedTiles  = 0u;
  uint32_t syncedTiles   = 0u;
  if (drewAnyLayer) {
    // Sync clean desktop plane into idle swapchain surfaces BEFORE re-compositing any persistent
    // cursor overlay so the cursor is never baked into swapchain backing stores.
    if (baseLayerDrawn && !newOverlayValid && primaryFullScreen) {
      syncedTiles = syncIdleSwapchainSurfaces (task, primarySid, primaryFmt);
    }

    // Re-composite the persistent overlay/cursor plane when a base-only swap updates the desktop
    // without touching the overlay layer, keeping a stationary cursor visible across redraws.
    if (baseLayerDrawn && !newOverlayValid && mOverlayValid && (mOverlaySurfaceId != 0u)) {
      IOSurface *ovSurf = surfRoot->lookupSurface (mOverlaySurfaceId, task);
      if (ovSurf != nullptr) {
        uint32_t            ow   = ovSurf->getWidth ();
        uint32_t            oh   = ovSurf->getHeight ();
        uint32_t            obpr = ovSurf->getBytesPerRow ();
        uint32_t            ofmt = ovSurf->getPixelFormat ();
        IOMemoryDescriptor *omd  = ovSurf->getMemoryDescriptor ();
        if ((omd != nullptr) && (ow > 0u) && (oh > 0u)) {
          const uint8_t *ovVa = acquireCachedSurfaceVa (task, mOverlaySurfaceId, omd);
          if (ovVa != nullptr) {
            compositeLayerCpu (ovVa, ow, oh, obpr, ofmt, mOverlaySrcRect[0], mOverlaySrcRect[1], mOverlaySrcRect[2],
                               mOverlaySrcRect[3], mOverlayDstRect[0], mOverlayDstRect[1], mOverlayDstRect[2],
                               mOverlayDstRect[3], true);
            int32_t ox0 = (mOverlayDstRect[2] > 0) ? mOverlayDstRect[0] : 0;
            int32_t oy0 = (mOverlayDstRect[3] > 0) ? mOverlayDstRect[1] : 0;
            int32_t ox1 = (mOverlayDstRect[2] > 0) ? (mOverlayDstRect[0] + mOverlayDstRect[2]) : (int32_t)mLogicalWidth;
            int32_t oy1 =
              (mOverlayDstRect[3] > 0) ? (mOverlayDstRect[1] + mOverlayDstRect[3]) : (int32_t)mLogicalHeight;
            if (ox0 < 0) {
              ox0 = 0;
            }
            if (oy0 < 0) {
              oy0 = 0;
            }
            if (ox1 > (int32_t)mLogicalWidth) {
              ox1 = (int32_t)mLogicalWidth;
            }
            if (oy1 > (int32_t)mLogicalHeight) {
              oy1 = (int32_t)mLogicalHeight;
            }
            if ((ox1 > ox0) && (oy1 > oy0)) {
              newOverlayRect[0] = ox0;
              newOverlayRect[1] = oy0;
              newOverlayRect[2] = ox1;
              newOverlayRect[3] = oy1;
              newOverlayValid   = true;
            }
          }
        }
        ovSurf->release ();
      } else {
        mOverlayValid     = false;
        mOverlaySurfaceId = 0u;
      }
    }

    mPrevOverlayValid = newOverlayValid;
    if (newOverlayValid) {
      memcpy (mPrevOverlayRect, newOverlayRect, sizeof (newOverlayRect));
    }
    if (!mConsoleAcquired) {
      mConsoleAcquired = true;
      acquireScreen    = true;
    }
    flushedTiles        = flushDirtyTilesToFb ();
    mDisplayedSurfaceId = (mBaseSurfaceId != 0u) ? mBaseSurfaceId : primarySid;
  }
  IOLockUnlock (mLock);

  surfRoot->release ();

  if (acquireScreen) {
    if (IOPlatformExpert *pe = getPlatform ()) {
      pe->setConsoleInfo (nullptr, kPEGraphicsMode);
      pe->setConsoleInfo (nullptr, kPEAcquireScreen);
      pe->setConsoleInfo (nullptr, kPEDisableScreen);
    }
  }

  if ((submitNum < 12u) || ((submitNum % 200u) == 0u)) {
    uint64_t tEndAbs   = 0;
    uint64_t elapsedNs = 0;
    clock_get_uptime (&tEndAbs);
    absolutetime_to_nanoseconds (tEndAbs - tStartAbs, &elapsedNs);
    IOLog ("AcSimpleFb: swap#%u done layers=%u dirty=%u/%u sync=%u us=%llu\n", swapId, activeLayerCount, flushedTiles,
           mTileCols * mTileRows, syncedTiles, (unsigned long long)(elapsedNs / 1000ULL));
  }

  SignalSharedEventPort (task, swapRelPort, swapRelVal);
  for (uint32_t layer = 0; layer < 4u; layer++) {
    SignalSharedEventPort (task, layerRelPorts[layer], layerRelVals[layer]);
  }

  uint64_t nowAbs = 0;
  clock_get_uptime (&nowAbs);

  IOLockLock (mSwapWaitLock);
  mCompletedSwapId = swapId;
  IOLockWakeup (mSwapWaitLock, const_cast<uint32_t *> (&mCompletedSwapId), false);
  IOLockUnlock (mSwapWaitLock);

  if (mClientLock != nullptr) {
    IOLockLock (mClientLock);
    for (uint32_t i = 0; i < kMaxClients; i++) {
      if (mClients[i] != nullptr) {
        mClients[i]->deliverSwapInfo (swapId, nowAbs);
      }
    }
    IOLockUnlock (mClientLock);
  }

  return kIOReturnSuccess;
}

IOReturn
AcSimpleFb::waitSwap (uint32_t targetSwapId, uint32_t timeoutMs)
{
  if (mSwapWaitLock == nullptr) {
    return kIOReturnSuccess;
  }
  if (timeoutMs == 0u) {
    timeoutMs = 100u;
  }
  if (timeoutMs > 2000u) {
    timeoutMs = 2000u;
  }

  uint64_t deadlineAbs = 0;
  clock_interval_to_deadline (timeoutMs, kMillisecondScale, &deadlineAbs);

  IOLockLock (mSwapWaitLock);
  while ((targetSwapId != 0u) && ((int32_t)(mCompletedSwapId - targetSwapId) < 0)) {
    uint64_t nowAbs = 0;
    clock_get_uptime (&nowAbs);
    if (nowAbs >= deadlineAbs) {
      IOLockUnlock (mSwapWaitLock);
      return kIOReturnTimeout;
    }
    IOLockSleepDeadline (mSwapWaitLock, const_cast<uint32_t *> (&mCompletedSwapId), deadlineAbs, THREAD_ABORTSAFE);
  }
  IOLockUnlock (mSwapWaitLock);
  return kIOReturnSuccess;
}

void
AcSimpleFb::cancelSwaps (uint32_t *outCurrentSwapId)
{
  if (outCurrentSwapId != nullptr) {
    *outCurrentSwapId = mCompletedSwapId;
  }
}

void
AcSimpleFb::notifyPowerChange (bool poweredOn)
{
  mPoweredOn = poweredOn;
  if (mClientLock == nullptr) {
    return;
  }
  uint64_t nowAbs = 0;
  clock_get_uptime (&nowAbs);
  IOLockLock (mClientLock);
  for (uint32_t i = 0; i < kMaxClients; i++) {
    if (mClients[i] != nullptr) {
      mClients[i]->deliverPowerStateNotify (nowAbs, poweredOn);
    }
  }
  IOLockUnlock (mClientLock);
}

IOReturn
AcSimpleFb::newUserClient (task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
                           IOUserClient **handler)
{
  if (handler == nullptr) {
    return kIOReturnBadArgument;
  }

  IOMobileFramebufferSimpleUserClient *client = OSTypeAlloc (IOMobileFramebufferSimpleUserClient);
  if (client == nullptr) {
    return kIOReturnNoMemory;
  }
  if (!client->initWithTask (owningTask, securityID, type, properties)) {
    client->release ();
    return kIOReturnError;
  }
  if (!client->attach (this)) {
    client->release ();
    return kIOReturnError;
  }
  if (!client->start (this)) {
    client->detach (this);
    client->release ();
    return kIOReturnError;
  }

  *handler = client;
  return kIOReturnSuccess;
}

// ============================================================================
// IOMobileFramebufferSimpleUserClient
// ============================================================================

bool
IOMobileFramebufferSimpleUserClient::initWithTask (task_t owningTask, void *securityToken, UInt32 type,
                                                   OSDictionary *properties)
{
  if (!IOUserClient::initWithTask (owningTask, securityToken, type, properties)) {
    return false;
  }
  mOwningTask = owningTask;
  mLock       = IOLockAlloc ();
  return (mLock != nullptr);
}

bool
IOMobileFramebufferSimpleUserClient::start (IOService *provider)
{
  if (!IOUserClient::start (provider)) {
    return false;
  }
  mFb = OSDynamicCast (AcSimpleFb, provider);
  if (mFb == nullptr) {
    return false;
  }
  mCanvasWidth  = mFb->logicalWidth ();
  mCanvasHeight = mFb->logicalHeight ();
  mFb->registerClient (this);
  IOLog ("IOMobileFramebufferSimpleUserClient: client opened (%ux%u)\n", mCanvasWidth, mCanvasHeight);
  return true;
}

IOReturn
IOMobileFramebufferSimpleUserClient::clientClose ()
{
  if (!isInactive ()) {
    terminate ();
  }
  return kIOReturnSuccess;
}

void
IOMobileFramebufferSimpleUserClient::stop (IOService *provider)
{
  if (mFb != nullptr) {
    mFb->unregisterClient (this);
    mFb = nullptr;
  }
  IOUserClient::stop (provider);
}

void
IOMobileFramebufferSimpleUserClient::free ()
{
  if (mFb != nullptr) {
    mFb->unregisterClient (this);
    mFb = nullptr;
  }
  if (mSwapInfoQueue != nullptr) {
    mSwapInfoQueue->release ();
    mSwapInfoQueue = nullptr;
  }
  if (mLock != nullptr) {
    IOLockFree (mLock);
    mLock = nullptr;
  }
  IOUserClient::free ();
}

IOReturn
IOMobileFramebufferSimpleUserClient::registerNotificationPort (mach_port_t port, UInt32 type,
                                                               io_user_reference_t refCon)
{
  (void)refCon;
  if (type >= kMaxNotifyTypes) {
    return kIOReturnBadArgument;
  }
  if (mLock == nullptr) {
    return kIOReturnNotReady;
  }

  IOLockLock (mLock);
  NotifySlot &slot = mNotify[type];
  slot.port        = port;
  if (slot.armed && (port != MACH_PORT_NULL) && (slot.cb != 0ULL)) {
    IOUserClient::setAsyncReference64 (slot.asyncRef, port, slot.cb, slot.refcon, mOwningTask);
  }
  if (type == kNotifySwapInfo) {
    if (mSwapInfoQueue == nullptr) {
      mSwapInfoQueue = IOSharedDataQueue::withCapacity (kSwapInfoQueueCap);
    }
    if (mSwapInfoQueue != nullptr) {
      mSwapInfoQueue->setNotificationPort (port);
    }
  }
  IOLockUnlock (mLock);
  return kIOReturnSuccess;
}

IOReturn
IOMobileFramebufferSimpleUserClient::clientMemoryForType (UInt32 type, IOOptionBits *options,
                                                          IOMemoryDescriptor **memory)
{
  if (memory == nullptr) {
    return kIOReturnBadArgument;
  }
  if (options != nullptr) {
    *options = 0;
  }
  if (type != kNotifySwapInfo) {
    *memory = nullptr;
    return kIOReturnUnsupported;
  }

  IOLockLock (mLock);
  if (mSwapInfoQueue == nullptr) {
    mSwapInfoQueue = IOSharedDataQueue::withCapacity (kSwapInfoQueueCap);
  }
  IOMemoryDescriptor *md = (mSwapInfoQueue != nullptr) ? mSwapInfoQueue->getMemoryDescriptor () : nullptr;
  IOLockUnlock (mLock);

  if (md == nullptr) {
    return kIOReturnNoMemory;
  }
  *memory = md;
  return kIOReturnSuccess;
}

void
IOMobileFramebufferSimpleUserClient::deliverVsyncNotify (uint32_t swapId, uint64_t vblAbsTime, uint64_t refreshTicks)
{
  if (mLock == nullptr) {
    return;
  }
  OSAsyncReference64 ref = {};
  bool               go  = false;
  IOLockLock (mLock);
  if (mNotify[kNotifySwapVbl].armed && (mNotify[kNotifySwapVbl].port != MACH_PORT_NULL)) {
    memcpy (ref, mNotify[kNotifySwapVbl].asyncRef, sizeof (ref));
    go = true;
  }
  IOLockUnlock (mLock);
  if (!go) {
    return;
  }

  uint64_t args[6] = {
    (uint32_t)(vblAbsTime & 0xFFFFFFFFULL),
    (uint32_t)(vblAbsTime >> 32),
    (uint32_t)(refreshTicks & 0xFFFFFFFFULL),
    (uint32_t)(refreshTicks >> 32),
    (uint32_t)swapId,
    0ULL,
  };
  IOReturn kr = IOUserClient::sendAsyncResult64WithOptions (ref, kIOReturnSuccess, args, 6u, 1u);
  if (mVsyncSentCount < 2u) {
    mVsyncSentCount++;
    IOLog ("IOMobileFramebufferSimpleUserClient: vsync#%u kr=0x%x ts=%llu dt=%llu\n", mVsyncSentCount, kr,
           (unsigned long long)vblAbsTime, (unsigned long long)refreshTicks);
  }
}

void
IOMobileFramebufferSimpleUserClient::deliverSwapInfo (uint32_t swapId, uint64_t vblAbsTime)
{
  if (mLock == nullptr) {
    return;
  }
  uint64_t dt = (mFb != nullptr) ? mFb->refreshTicks () : 400000ULL;
  IOLockLock (mLock);
  if ((mSwapInfoQueue != nullptr) && mNotify[kNotifySwapInfo].armed) {
    uint32_t mask    = mNotify[kNotifySwapInfo].tagMask;
    uint64_t msg[32] = {};
    uint32_t count   = 2u;
    msg[0]           = mask;
    msg[1]           = swapId;
    for (uint32_t bit = 0; (bit < kNotifyInfoNameCount) && (count < 32u); bit++) {
      if (((mask >> bit) & 1u) != 0u) {
        if ((bit == 6u) || (bit == 8u) || (bit == 9u) || (bit == 26u)) {
          msg[count++] = vblAbsTime;
        } else if ((bit == 11u) || (bit == 12u) || (bit == 25u)) {
          msg[count++] = dt;
        } else {
          msg[count++] = 0ULL;
        }
      }
    }
    (void)mSwapInfoQueue->enqueue (msg, count * sizeof (uint64_t));
  }
  IOLockUnlock (mLock);
}

void
IOMobileFramebufferSimpleUserClient::deliverHotPlugNotify (uint64_t connected)
{
  if (mLock == nullptr) {
    return;
  }
  OSAsyncReference64 ref = {};
  bool               go  = false;
  IOLockLock (mLock);
  if (mNotify[kNotifyHotPlug].armed && (mNotify[kNotifyHotPlug].port != MACH_PORT_NULL)) {
    memcpy (ref, mNotify[kNotifyHotPlug].asyncRef, sizeof (ref));
    go = true;
  }
  IOLockUnlock (mLock);
  if (!go) {
    return;
  }
  uint64_t args[2] = {(uint32_t)(connected & 0xFFFFFFFFULL), (uint32_t)(connected >> 32)};
  (void)IOUserClient::sendAsyncResult64WithOptions (ref, kIOReturnSuccess, args, 2u, 1u);
}

void
IOMobileFramebufferSimpleUserClient::deliverPowerStateNotify (uint64_t absTime, bool poweredOn)
{
  if (mLock == nullptr) {
    return;
  }
  OSAsyncReference64 ref = {};
  bool               go  = false;
  IOLockLock (mLock);
  if (mNotify[kNotifyPowerState].armed && (mNotify[kNotifyPowerState].port != MACH_PORT_NULL)) {
    memcpy (ref, mNotify[kNotifyPowerState].asyncRef, sizeof (ref));
    go = true;
  }
  IOLockUnlock (mLock);
  if (!go) {
    return;
  }
  uint64_t args[2] = {absTime, poweredOn ? 2ULL : 0ULL};
  (void)IOUserClient::sendAsyncResult64WithOptions (ref, kIOReturnSuccess, args, 2u, 1u);
}

void
IOMobileFramebufferSimpleUserClient::logSelectorOnce (uint32_t selector, const IOExternalMethodArguments *args)
{
  uint32_t *bucket = nullptr;
  uint32_t  bit    = 0;
  if (selector < 32u) {
    bucket = &mLoggedSelectorsLow;
    bit    = 1u << selector;
  } else if (selector < 64u) {
    bucket = &mLoggedSelectorsMid;
    bit    = 1u << (selector - 32u);
  } else if (selector < 96u) {
    bucket = &mLoggedSelectorsHigh;
    bit    = 1u << (selector - 64u);
  }
  if ((bucket != nullptr) && ((*bucket & bit) == 0u)) {
    *bucket |= bit;
    IOLog ("IOMobileFramebufferSimpleUserClient: sel=%u scIn=%u stIn=%u scOut=%u stOut=%u\n", selector,
           args->scalarInputCount, args->structureInputSize, args->scalarOutputCount, args->structureOutputSize);
  }
}

IOReturn
IOMobileFramebufferSimpleUserClient::externalMethod (uint32_t selector, IOExternalMethodArguments *args,
                                                     IOExternalMethodDispatch *dispatch, OSObject *target,
                                                     void *reference)
{
  (void)dispatch;
  (void)target;
  (void)reference;

  if ((mFb == nullptr) || (args == nullptr)) {
    return kIOReturnNotAttached;
  }
  if (selector > 92u) {
    return kIOReturnBadArgument;
  }

  logSelectorOnce (selector, args);

  switch (selector) {
    case 3u: { // s_default_fb_surface(w, h) -> surfaceID
      uint32_t reqW = (args->scalarInputCount >= 1u) ? (uint32_t)args->scalarInput[0] : mFb->logicalWidth ();
      uint32_t reqH = (args->scalarInputCount >= 2u) ? (uint32_t)args->scalarInput[1] : mFb->logicalHeight ();
      uint32_t sid  = 0;
      IOReturn kr   = mFb->getOrCreateDefaultSurface (mOwningTask, reqW, reqH, &sid);
      if ((kr == kIOReturnSuccess) && (args->scalarOutputCount >= 1u)) {
        args->scalarOutput[0] = sid;
      }
      return kr;
    }

    case 4u: { // s_swap_start() -> swapID
      if (args->scalarOutputCount >= 1u) {
        args->scalarOutput[0] = mFb->allocNextSwapId ();
      }
      return kIOReturnSuccess;
    }

    case 5u: { // s_swap_submit(IOMFBSwapRec[1416])
      return mFb->submitSwap (mOwningTask, reinterpret_cast<const uint8_t *> (args->structureInput),
                              args->structureInputSize);
    }

    case 6u: { // s_swap_wait(swapID, timeoutMs, flags)
      uint32_t targetId  = (args->scalarInputCount >= 1u) ? (uint32_t)args->scalarInput[0] : 0u;
      uint32_t timeoutMs = (args->scalarInputCount >= 2u) ? (uint32_t)args->scalarInput[1] : 100u;
      return mFb->waitSwap (targetId, timeoutMs);
    }

    case 7u: { // s_get_framebuffer_id() -> 0
      if (args->scalarOutputCount >= 1u) {
        args->scalarOutput[0] = 0ULL;
      }
      return kIOReturnSuccess;
    }

    case 8u: { // s_get_display_size() -> (w, h)
      if (args->scalarOutputCount >= 2u) {
        args->scalarOutput[0] = mFb->logicalWidth ();
        args->scalarOutput[1] = mFb->logicalHeight ();
      }
      return kIOReturnSuccess;
    }

    case 12u: { // s_request_power_change(powerState)
      bool on = (args->scalarInputCount >= 1u) ? (args->scalarInput[0] != 0ULL) : true;
      mFb->notifyPowerChange (on);
      return kIOReturnSuccess;
    }

    case 14u: { // s_set_flags(mask, val) -> flags
      if (args->scalarInputCount >= 2u) {
        uint32_t mask = (uint32_t)args->scalarInput[0];
        uint32_t val  = (uint32_t)args->scalarInput[1];
        mFlags        = (mFlags & ~mask) | (val & mask);
      }
      if (args->scalarOutputCount >= 1u) {
        args->scalarOutput[0] = mFlags;
      }
      return kIOReturnSuccess;
    }

    case 15u: { // s_set_debug_flags(mask, val) -> debugFlags
      if (args->scalarInputCount >= 2u) {
        uint32_t mask = (uint32_t)args->scalarInput[0];
        uint32_t val  = (uint32_t)args->scalarInput[1];
        mDebugFlags   = (mDebugFlags & ~mask) | (val & mask);
      }
      if (args->scalarOutputCount >= 1u) {
        args->scalarOutput[0] = mDebugFlags;
      }
      return kIOReturnSuccess;
    }

    case 18u: { // s_is_main_display() -> 1
      if (args->scalarOutputCount >= 1u) {
        args->scalarOutput[0] = 1ULL;
      }
      return kIOReturnSuccess;
    }

    case 23u: { // s_set_digital_out_mode(timingID, colorID)
      uint32_t timingId = (args->scalarInputCount >= 1u) ? (uint32_t)args->scalarInput[0] : 1u;
      uint32_t colorId  = (args->scalarInputCount >= 2u) ? (uint32_t)args->scalarInput[1] : 1u;
      mFb->setDigitalOutMode (timingId, colorId);
      IOLog ("IOMobileFramebufferSimpleUserClient: set_digital_out_mode timing=%u color=%u\n", timingId, colorId);
      return kIOReturnSuccess;
    }

    case 25u: { // s_get_digital_out_state() -> 1 (connected)
      if (args->scalarOutputCount >= 1u) {
        args->scalarOutput[0] = 1ULL;
      }
      return kIOReturnSuccess;
    }

    case 27u: { // s_get_gamma_table
      if ((args->structureOutput != nullptr) && (args->structureOutputSize > 0u)) {
        memset (args->structureOutput, 0, args->structureOutputSize);
      }
      return kIOReturnSuccess;
    }

    case 28u: // s_get_dot_pitch
    case 90u: // s_get_dot_pitch_float
      return kIOReturnUnsupported;

    case 29u: { // s_get_display_area() -> { uint32_t w, uint32_t h }
      if ((args->structureOutput != nullptr) && (args->structureOutputSize >= 8u)) {
        uint32_t area[2] = {mFb->logicalWidth (), mFb->logicalHeight ()};
        memcpy (args->structureOutput, area, sizeof (area));
        args->structureOutputSize = sizeof (area);
      }
      return kIOReturnSuccess;
    }

    case 49u: { // s_surface_is_replaceable(sid) -> 1 (copied synchronously during submitSwap)
      if (args->scalarOutputCount >= 1u) {
        args->scalarOutput[0] = 1ULL;
      }
      return kIOReturnSuccess;
    }

    case 51u: { // s_set_color_remap_mode(mode)
      if (args->scalarInputCount >= 1u) {
        mColorRemapMode = (uint32_t)args->scalarInput[0];
      }
      return kIOReturnSuccess;
    }

    case 52u:   // s_swap_cancel
    case 81u: { // s_swap_cancel_all
      mFb->cancelSwaps (nullptr);
      return kIOReturnSuccess;
    }

    case 53u: { // s_set_canvas_size(w, h)
      if (args->scalarInputCount >= 2u) {
        mCanvasWidth  = (uint32_t)args->scalarInput[0];
        mCanvasHeight = (uint32_t)args->scalarInput[1];
      }
      return kIOReturnSuccess;
    }

    case 54u: { // s_get_matrix(loc) -> 3x3 fixed identity (72 bytes)
      if ((args->structureOutput != nullptr) && (args->structureOutputSize >= 72u)) {
        uint64_t mat[9] = {};
        mat[0]          = (1ULL << 16);
        mat[4]          = (1ULL << 16);
        mat[8]          = (1ULL << 16);
        memcpy (args->structureOutput, mat, sizeof (mat));
        args->structureOutputSize = 72u;
      }
      return kIOReturnSuccess;
    }

    case 57u: { // s_get_color_remap_mode()
      if (args->scalarOutputCount >= 1u) {
        args->scalarOutput[0] = mColorRemapMode;
      }
      return kIOReturnSuccess;
    }

    case 67u: { // s_splc_get_brightness() -> max (0x10000)
      if (args->scalarOutputCount >= 1u) {
        args->scalarOutput[0] = 0x10000ULL;
      }
      return kIOReturnSuccess;
    }

    case 72u: { // s_set_notify(callback, refcon, notifyType, tagMask)
      if (args->scalarInputCount < 3u) {
        return kIOReturnBadArgument;
      }
      uint64_t cb     = args->scalarInput[0];
      uint64_t refcon = args->scalarInput[1];
      uint32_t ntype  = (uint32_t)args->scalarInput[2];
      uint32_t tmask  = (args->scalarInputCount >= 4u) ? (uint32_t)args->scalarInput[3] : 0u;
      if (ntype >= kMaxNotifyTypes) {
        return kIOReturnBadArgument;
      }

      bool fireHotPlug = false;
      bool hasPort     = false;
      IOLockLock (mLock);
      NotifySlot &slot = mNotify[ntype];
      hasPort          = (slot.port != MACH_PORT_NULL);
      if (cb != 0ULL) {
        slot.cb      = cb;
        slot.refcon  = refcon;
        slot.armed   = true;
        slot.tagMask = tmask;
        if (hasPort) {
          IOUserClient::setAsyncReference64 (slot.asyncRef, slot.port, cb, refcon, mOwningTask);
        }
        if (ntype == kNotifyHotPlug) {
          fireHotPlug = true;
        }
      } else {
        slot.cb      = 0ULL;
        slot.refcon  = 0ULL;
        slot.armed   = false;
        slot.tagMask = 0u;
      }
      IOLockUnlock (mLock);

      IOLog ("IOMobileFramebufferSimpleUserClient: set_notify type=%u cb=%d port=%d mask=0x%x\n", ntype,
             (cb != 0ULL) ? 1 : 0, hasPort ? 1 : 0, tmask);

      if (fireHotPlug) {
        deliverHotPlugNotify (1ULL);
      }
      return kIOReturnSuccess;
    }

    case 73u: { // s_set_tag_mask(notifyType, tagMask)
      if (args->scalarInputCount < 2u) {
        return kIOReturnBadArgument;
      }
      uint32_t ntype = (uint32_t)args->scalarInput[0];
      uint32_t tmask = (uint32_t)args->scalarInput[1];
      if (ntype >= kMaxNotifyTypes) {
        return kIOReturnBadArgument;
      }
      IOLockLock (mLock);
      mNotify[ntype].tagMask = tmask;
      IOLockUnlock (mLock);
      return kIOReturnSuccess;
    }

    case 74u: { // s_supported_frame_info(index) -> (count=27, useDataQueue=1), structOut[64]=name
      uint32_t idx = (args->scalarInputCount >= 1u) ? (uint32_t)args->scalarInput[0] : 0u;
      if (idx >= kNotifyInfoNameCount) {
        return kIOReturnBadArgument;
      }
      if (args->scalarOutputCount >= 2u) {
        args->scalarOutput[0] = kNotifyInfoNameCount;
        args->scalarOutput[1] = 1ULL;
      }
      if ((args->structureOutput != nullptr) && (args->structureOutputSize > 0u)) {
        memset (args->structureOutput, 0, args->structureOutputSize);
        strlcpy (reinterpret_cast<char *> (args->structureOutput), kNotifyInfoNames[idx], args->structureOutputSize);
      }
      return kIOReturnSuccess;
    }

    case 77u: { // s_get_current_absolute_time()
      if (args->scalarOutputCount >= 1u) {
        uint64_t now = 0;
        clock_get_uptime (&now);
        args->scalarOutput[0] = now;
      }
      return kIOReturnSuccess;
    }

    case 79u: { // s_get_block(blockType, flags, ...)
      uint32_t blockType = (args->scalarInputCount >= 1u) ? (uint32_t)args->scalarInput[0] : 0u;
      if ((args->structureOutput != nullptr) && (args->structureOutputSize > 0u)) {
        memset (args->structureOutput, 0, args->structureOutputSize);
        if ((blockType == 65u) && (args->structureOutputSize >= 12u)) {
          uint32_t ids[2] = {mFb->activeTimingId (), mFb->activeColorId ()};
          memcpy (reinterpret_cast<uint8_t *> (args->structureOutput) + 4u, ids, sizeof (ids));
        }
      }
      return kIOReturnSuccess;
    }

    case 85u: { // s_get_buf_block
      if ((args->structureOutput != nullptr) && (args->structureOutputSize > 0u)) {
        memset (args->structureOutput, 0, args->structureOutputSize);
      }
      return kIOReturnSuccess;
    }

    case 80u: { // s_get_link_quality
      if (args->scalarOutputCount >= 1u) {
        args->scalarOutput[0] = 100ULL;
      }
      return kIOReturnSuccess;
    }

    case 82u: { // s_get_protection_options
      if (args->scalarOutputCount >= 1u) {
        args->scalarOutput[0] = 0ULL;
      }
      return kIOReturnSuccess;
    }

    case 83u: { // s_displayed_fb_surface(layer)
      if (args->scalarOutputCount >= 1u) {
        args->scalarOutput[0] = 0ULL;
      }
      return kIOReturnNotFound;
    }

    case 91u: { // s_swap_get_current() -> swapID
      if (args->scalarOutputCount >= 1u) {
        args->scalarOutput[0] = mFb->currentSwapId ();
      }
      return kIOReturnSuccess;
    }

    case 92u: { // s_swap_cancel_all_get_current() -> swapID
      uint32_t cur = 0;
      mFb->cancelSwaps (&cur);
      if (args->scalarOutputCount >= 1u) {
        args->scalarOutput[0] = cur;
      }
      return kIOReturnSuccess;
    }

    // Benign configuration / no-op selectors used by CoreDisplay/SkyLight.
    case 0u:
    case 10u:
    case 11u:
    case 13u:
    case 16u:
    case 17u:
    case 19u:
    case 20u:
    case 22u:
    case 26u:
    case 30u:
    case 31u:
    case 33u:
    case 34u:
    case 35u:
    case 41u:
    case 43u:
    case 44u:
    case 50u:
    case 55u:
    case 66u:
    case 68u:
    case 69u:
    case 78u:
    case 84u:
    case 87u:
    case 88u:
    case 89u:
      return kIOReturnSuccess;

    case 24u:
    case 42u: {
      if ((args->structureOutput != nullptr) && (args->structureOutputSize > 0u)) {
        memset (args->structureOutput, 0, args->structureOutputSize);
      }
      return kIOReturnSuccess;
    }

    default:
      return kIOReturnUnsupported;
  }
}
