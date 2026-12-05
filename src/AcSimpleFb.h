/*
 * Copyright (c) 2026, A64Core Contributors. All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef AC_SIMPLE_FB_H_
#define AC_SIMPLE_FB_H_

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOSharedDataQueue.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOWorkLoop.h>
#include <stdint.h>

// Minimal declaration of Apple's IOMobileFramebuffer abstract base class
// exported by com.apple.iokit.IOMobileGraphicsFamily (sizeof == sizeof(IOService)).
class IOMobileFramebuffer : public IOService {
  OSDeclareAbstractStructors (IOMobileFramebuffer)
};

class IOMobileFramebufferSimpleUserClient;

class AcSimpleFb : public IOMobileFramebuffer {
OSDeclareDefaultStructors (AcSimpleFb)

  public : virtual bool start (IOService *provider) override;
  virtual void     stop (IOService *provider) override;
  virtual void     free () override;
  virtual IOReturn newUserClient (task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
                                  IOUserClient **handler) override;
  virtual IOReturn setProperties (OSObject *properties) override;
  virtual IOReturn setPowerState (unsigned long powerStateOrdinal, IOService *whatDevice) override;

  void registerClient (IOMobileFramebufferSimpleUserClient *client);
  void unregisterClient (IOMobileFramebufferSimpleUserClient *client);

  uint32_t logicalWidth () const
  {
    return mLogicalWidth;
  }
  uint32_t logicalHeight () const
  {
    return mLogicalHeight;
  }
  uint32_t physWidth () const
  {
    return mPhysWidth;
  }
  uint32_t physHeight () const
  {
    return mPhysHeight;
  }
  uint32_t rotation () const
  {
    return mRotation;
  }
  uint64_t refreshTicks () const
  {
    return mRefreshTicks;
  }
  uint32_t displayedSurfaceId () const
  {
    return mDisplayedSurfaceId;
  }
  uint32_t currentSwapId () const
  {
    return mCompletedSwapId;
  }
  uint32_t activeTimingId () const
  {
    return mActiveTimingId;
  }
  uint32_t activeColorId () const
  {
    return mActiveColorId;
  }
  void setDigitalOutMode (uint32_t timingId, uint32_t colorId)
  {
    mActiveTimingId = (timingId != 0u) ? timingId : 1u;
    mActiveColorId  = (colorId != 0u) ? colorId : 1u;
  }
  uint32_t allocNextSwapId ();

  IOReturn getOrCreateDefaultSurface (task_t task, uint32_t reqW, uint32_t reqH, uint32_t *outSurfaceId);
  IOReturn submitSwap (task_t task, const uint8_t *swapRec, uint32_t swapRecSize);
  IOReturn waitSwap (uint32_t targetSwapId, uint32_t timeoutMs);
  void     cancelSwaps (uint32_t *outCurrentSwapId);
  void     notifyPowerChange (bool poweredOn);

private:
  static constexpr uint32_t kMaxClients        = 16u;
  static constexpr uint32_t kMaxSwapchainSlots = 4u;
  static constexpr uint32_t kMaxCachedMaps     = 8u;
  static constexpr uint32_t kTileShift         = 4u;
  static constexpr uint32_t kTileSize          = (1u << kTileShift);
  static constexpr uint32_t kVsyncPeriodUs     = 16667u;

  struct SwapchainSlot {
    uint32_t sid       = 0u;
    uint32_t width     = 0u;
    uint32_t height    = 0u;
    uint32_t format    = 0u;
    uint64_t syncedGen = 0ULL;
  };

  struct CachedSurfaceMap {
    task_t              task     = nullptr;
    uint32_t            sid      = 0u;
    IOMemoryDescriptor *md       = nullptr;
    IOMemoryMap        *map      = nullptr;
    uint8_t            *va       = nullptr;
    uint64_t            lastUsed = 0ULL;
    bool                prepared = false;
  };

  IOLock                              *mLock                 = nullptr;
  IOLock                              *mClientLock           = nullptr;
  IOLock                              *mSwapWaitLock         = nullptr;
  IOWorkLoop                          *mWorkLoop             = nullptr;
  IOTimerEventSource                  *mVsyncTimer           = nullptr;
  IOMobileFramebufferSimpleUserClient *mClients[kMaxClients] = {};

  uint32_t mPhysWidth     = 0;
  uint32_t mPhysHeight    = 0;
  uint32_t mPhysStride    = 0;
  uint32_t mRotation      = 0;
  uint32_t mLogicalWidth  = 0;
  uint32_t mLogicalHeight = 0;
  uint64_t mRefreshTicks  = 400000ULL;

  IOMemoryDescriptor       *mFbDesc                        = nullptr;
  IOMemoryMap              *mFbMap                         = nullptr;
  uint8_t                  *mFbVirt                        = nullptr;
  uint64_t                  mFbBase                        = 0;
  uint64_t                  mFbSize                        = 0;
  IOBufferMemoryDescriptor *mShadowDesc                    = nullptr;
  uint8_t                  *mShadowVirt                    = nullptr;
  uint32_t                  mShadowStride                  = 0;
  uint64_t                  mShadowSize                    = 0;
  uint8_t                  *mDirtyTiles                    = nullptr;
  uint64_t                 *mTileGen                       = nullptr;
  uint32_t                  mTileCols                      = 0;
  uint32_t                  mTileRows                      = 0;
  uint32_t                  mDirtyTileCount                = 0;
  uint64_t                  mFrameGen                      = 0;
  SwapchainSlot             mSwapchain[kMaxSwapchainSlots] = {};
  CachedSurfaceMap          mMapCache[kMaxCachedMaps]      = {};
  uint64_t                  mMapCacheClock                 = 0ULL;
  uint32_t                  mLastSingleSid                 = 0u;
  uint32_t                  mLastSingleLockSeed            = 0u;
  uint32_t                  mLastSingleUnlockSeed          = 0u;
  int32_t                   mLastSingleRects[8]            = {};
  uint32_t                  mBaseSurfaceId                 = 0u;
  int32_t                   mBaseSrcRect[4]                = {};
  int32_t                   mBaseDstRect[4]                = {};
  bool                      mPrevOverlayValid              = false;
  int32_t                   mPrevOverlayRect[4]            = {};
  bool                      mOverlayValid                  = false;
  uint32_t                  mOverlayLayerIdx               = 0u;
  uint32_t                  mOverlaySurfaceId              = 0u;
  int32_t                   mOverlaySrcRect[4]             = {};
  int32_t                   mOverlayDstRect[4]             = {};
  bool                      mForceFullFlush                = true;
  bool                      mConsoleAcquired               = false;

  void      *mDefaultSurface     = nullptr; // IOSurface*
  IOService *mSurfaceRoot        = nullptr; // Cached IOSurfaceRoot*
  uint32_t   mDefaultSurfaceId   = 0;
  uint32_t   mDisplayedSurfaceId = 0;
  uint32_t   mActiveTimingId     = 1u;
  uint32_t   mActiveColorId      = 1u;
  uint32_t   mNextSwapId         = 1u;
  uint32_t   mCompletedSwapId    = 0u;
  uint32_t   mSwapSubmitCount    = 0u;
  bool       mPoweredOn          = true;
  bool       mPmInitialized      = false;
  bool       mOwnsSingleton      = false;

  void     evictSurfaceMapSlot (CachedSurfaceMap &slot);
  void     flushSurfaceMapCache ();
  void     invalidateCachedSurface (task_t task, uint32_t sid);
  uint8_t *acquireCachedSurfaceVa (task_t task, uint32_t sid, IOMemoryDescriptor *md);
  void     publishDisplayProperties ();
  void     cleanupResources ();
  void     onVsyncTick ();
  void     markLogicalTileDirty (uint32_t lx, uint32_t ly);
  void compositeLayerCpu (const uint8_t *srcPixels, uint32_t srcW, uint32_t srcH, uint32_t srcStride, uint32_t srcFmt,
                          int32_t srcX, int32_t srcY, int32_t srcRectW, int32_t srcRectH, int32_t dstX, int32_t dstY,
                          int32_t dstW, int32_t dstH, bool alphaBlend);
  void flushLogicalTileRotated (uint32_t tc, uint32_t tr);
  uint32_t flushDirtyTilesToFb ();
  uint32_t syncIdleSwapchainSurfaces (task_t task, uint32_t activeSid, uint32_t activeFmt);

  static void vsyncTimerTrampoline (OSObject *owner, IOTimerEventSource *sender);
};

class IOMobileFramebufferSimpleUserClient : public IOUserClient {
OSDeclareDefaultStructors (IOMobileFramebufferSimpleUserClient)

  public : virtual bool initWithTask (task_t owningTask, void *securityToken, UInt32 type,
                                      OSDictionary *properties) override;
  virtual bool     start (IOService *provider) override;
  virtual IOReturn clientClose () override;
  virtual void     stop (IOService *provider) override;
  virtual void     free () override;
  virtual IOReturn registerNotificationPort (mach_port_t port, UInt32 type, io_user_reference_t refCon) override;
  virtual IOReturn clientMemoryForType (UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override;
  virtual IOReturn externalMethod (uint32_t selector, IOExternalMethodArguments *args,
                                   IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) override;

  void deliverVsyncNotify (uint32_t swapId, uint64_t vblAbsTime, uint64_t refreshTicks);
  void deliverSwapInfo (uint32_t swapId, uint64_t vblAbsTime);
  void deliverHotPlugNotify (uint64_t connected);
  void deliverPowerStateNotify (uint64_t absTime, bool poweredOn);

private:
  static constexpr uint32_t kMaxNotifyTypes = 8u;

  struct NotifySlot {
    mach_port_t        port     = MACH_PORT_NULL;
    uint64_t           cb       = 0;
    uint64_t           refcon   = 0;
    uint32_t           tagMask  = 0;
    bool               armed    = false;
    OSAsyncReference64 asyncRef = {};
  };

  AcSimpleFb        *mFb                      = nullptr;
  task_t             mOwningTask              = nullptr;
  IOLock            *mLock                    = nullptr;
  IOSharedDataQueue *mSwapInfoQueue           = nullptr;
  NotifySlot         mNotify[kMaxNotifyTypes] = {};
  uint32_t           mFlags                   = 0;
  uint32_t           mDebugFlags              = 0;
  uint32_t           mColorRemapMode          = 0;
  uint32_t           mCanvasWidth             = 0;
  uint32_t           mCanvasHeight            = 0;
  uint32_t           mLoggedSelectorsLow      = 0;
  uint32_t           mLoggedSelectorsMid      = 0;
  uint32_t           mLoggedSelectorsHigh     = 0;
  uint32_t           mVsyncSentCount          = 0;

  void logSelectorOnce (uint32_t selector, const IOExternalMethodArguments *args);
};

#endif /* AC_SIMPLE_FB_H_ */
