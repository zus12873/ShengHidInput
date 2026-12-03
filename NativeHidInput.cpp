// SPDX-License-Identifier: BSD-2-Clause-Patent
// Keyboard/consumer/digitizer reports through the selected IOHIDDevice interface.
// Source-interface compilation does not qualify a target family's binary ABI.
#if defined(__arm64e__) && !(defined(NATIVE_HID_SOURCE_API) && NATIVE_HID_SOURCE_API)
#error "The original HID ABI path is arm64 iOS 17 only; use the source API build for arm64e."
#endif
#if defined(NATIVE_HID_SOURCE_API) && NATIVE_HID_SOURCE_API
#include <IOKit/hid/IOHIDDevice.h>
#else
#include "OriginalHidDeviceABI.h"
#endif
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <pexpert/pexpert.h>
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IONotifier.h>
#include <kern/clock.h>
#include "PenMotion.h"
#include "PenBlePressure.h"
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSData.h>
#if defined(NATIVE_HID_SOURCE_API) && NATIVE_HID_SOURCE_API
#include <IOKit/hid/IOHIDElement.h>
#endif
#endif
#if __has_feature(ptrauth_calls)
#include <ptrauth.h>
#endif
extern "C" void native_hid_input_observed(unsigned,int);
extern "C" void native_hid_live_checkpoint(IOService *);
extern "C" bool native_hid_input_requested(void);
extern "C" void native_touch_set_sink(void (*)(void *), void *) __attribute__((weak_import));
// Optional hardware buttons fed by the board button driver: a mask of report 2 bits, sent on every change.
extern "C" void native_buttons_set_sink(void (*)(void *, uint32_t), void *) __attribute__((weak_import));
// Optional touch digitizer fed by the board touch probe (kits/sheng/TouchProbe.cpp): finger set published with a seqlock.
extern "C" {
extern volatile uint32_t native_touch_seq, native_touch_count, native_touch_hid_reports;
extern volatile int native_touch_xs[12], native_touch_ys[12], native_touch_ids[12];
}
// Keyboard Application collection ensures the original generic keyboard
// personality can match. Report 2 carries the Consumer buttons, bit 0 Menu (Home),
// bit 1 Power, bit 2 Volume Increment, bit 3 Volume Decrement. Report 1 is an
// ordinary boot keyboard report.
static const unsigned char descriptor[]={
    0x05,0x01,0x09,0x06,0xa1,0x01,0x85,0x01,
    0x05,0x07,0x19,0xe0,0x29,0xe7,0x15,0x00,0x25,0x01,
    0x75,0x01,0x95,0x08,0x81,0x02,
    0x75,0x08,0x95,0x01,0x81,0x03,
    0x19,0x00,0x29,0x65,0x15,0x00,0x25,0x65,
    0x75,0x08,0x95,0x06,0x81,0x00,
    0x85,0x02,0x05,0x0c,0x09,0x40,0x09,0x30,0x09,0xe9,0x09,0xea,0x15,0x00,0x25,0x01,
    0x75,0x01,0x95,0x04,0x81,0x02,
    0x75,0x04,0x95,0x01,0x81,0x03,0xc0
};
// Report 3: ten-finger Touch Screen collection (Tip Switch, Touch Valid, Contact Identifier, X, Y per finger, then Contact Count).
// Touch Valid (0x47) is the finger confidence: IOHIDEventDriver turns a finger transducer whose value is 0 into a hand (palm), which
// multi-finger and system edge gestures ignore, so every finger, down or lifting, sends 1.
// Coordinates are normalised to 0..32767 on both axes by the producer.
#define FINGER_DESC \
    0x09,0x22,0xa1,0x02, 0x09,0x42,0x15,0x00,0x25,0x01,0x75,0x01,0x95,0x01,0x81,0x02, 0x09,0x47,0x81,0x02, 0x75,0x06,0x95,0x01,0x81,0x03, \
    0x09,0x51,0x75,0x08,0x95,0x01,0x15,0x00,0x26,0xff,0x00,0x81,0x02, \
    0x05,0x01,0x09,0x30,0x15,0x00,0x26,0xff,0x7f,0x75,0x10,0x95,0x01,0x81,0x02, 0x09,0x31,0x81,0x02, 0x05,0x0d, 0xc0,
static const unsigned char touchDescriptor[]={
    0x05,0x0d,0x09,0x04,0xa1,0x01,0x85,0x03,
    FINGER_DESC FINGER_DESC FINGER_DESC FINGER_DESC FINGER_DESC
    FINGER_DESC FINGER_DESC FINGER_DESC FINGER_DESC FINGER_DESC
    0x09,0x54,0x75,0x08,0x95,0x01,0x15,0x00,0x26,0xff,0x00,0x81,0x02,0xc0
};
#define TOUCH_FINGERS 10
// Edge contacts (int-163). A contact that starts within ~3 mm of a panel edge carries kIOHIDDigitizerEventFromEdgeTip (0x800) in its
// finger events' event mask for its whole life, as Apple's multitouch stack reports it (MultitouchHID). UIKit derives UITouch's edge
// type from that bit alone (_UIEventHIDTouchEdgeTypeForHIDEvent: 0x800/0x1000/0x2000/0x40000 -> 1..4), and every screen-edge
// recognizer of SpringBoard fails at once on edge type 0: int-162 logged edge=0 for touches starting 2 pt above the bottom edge and
// SBHomeGesturePanGestureRecognizer / SBFluidSwitcherScreenEdgePanGestureRecognizer going 0->5, so no home or switcher gesture.
// The original IOHIDEventDriver (IOHIDFamily-2031.120.4) never sets the bit. Its dispatchEvent (IOHIDEventService slot 198, the slot
// 37 of IOHIDFamily's indirect calls use) is wrapped for this device's driver only, in a copy of its vtable; the wrapper adds the bit
// to the finger children of each digitizer collection and calls the original. IOHIDEvent virtuals of that version: getType 18,
// getIntegerValue 23, setIntegerValue 24, getFixedValue 25 (setIntegerValue/getIntegerValue at +0xc0/+0xb8 in the driver's own
// calls); _children at +24 (IOHIDEvent.h; appendChild stores into it and free releases it). _parent is never set (appendChild only
// stores the child, int-163 skipped every finger by comparing it), so each child is an IOHIDEvent by its class instead.
namespace edge {
#if defined(NATIVE_HID_SOURCE_API) && NATIVE_HID_SOURCE_API && !__has_feature(ptrauth_calls)
// Source-only bring-up without pointer authentication emits ordinary digitizer reports: a copied vtable of another family's ABI is never used.
extern "C" {volatile uint32_t native_touch_hid_multi[3];}
extern "C" {volatile uint32_t native_touch_edge_stats[4];} // installed stays zero
static void install(IORegistryEntry *) {}
#else
enum {kSlots=256,kDispatch=198,kGetType=18,kGetInteger=23,kSetInteger=24,kGetFixed=25,kContacts=256};
enum : uint32_t {kDigitizer=11,kX=0xB0000,kY=0xB0001,kIndex=0xB0005,kMask=0xB0007,kTouch=0xB0009,kMaskTouch=2,kFromEdgeTip=0x800};
// 48 panel pixels of 3048 x 2032 (the sweet reference uses 48 px), in the driver's normalised IOFixed coordinates.
static const int32_t kEdgeX=48*65536/3048,kEdgeY=48*65536/2032;
#if __has_feature(ptrauth_calls)
static void (*originalDispatch)(IOService *,OSObject *,IOOptionBits);
#else
static uintptr_t originalDispatch;
#endif
static bool fromEdge[kContacts];
extern "C" {volatile uint32_t native_touch_edge_stats[4];}   // [0] installed, [1] contacts begun, [2] of them at an edge, [3] skipped events
// [0] reports with two or more fingers down, [1] the most fingers down in one report, [2] tip-up entries sent for vanished fingers
extern "C" {volatile uint32_t native_touch_hid_multi[3];}
#if __has_feature(ptrauth_calls)
// arm64e (iPadOS 27): an object's vtable pointer is signed with the DA key (address of the object, discriminator 0xcda1 of OSMetaClassBase),
// each slot with the IA key (address of the slot, the discriminator of the virtual function). IOHIDFamily-2238.120.5 keeps the slot numbers
// above; the discriminators are those of 24A446's vtables.
enum : uint16_t {kDivDispatch=0x1134,kDivGetType=0x8758,kDivGetInteger=0x02c5,kDivSetInteger=0x130e,kDivGetFixed=0xf637,kVptrDiscriminator=0xcda1};
static void **vtableOf(void *object) {
    return reinterpret_cast<void **>(ptrauth_auth_data(*reinterpret_cast<void **>(object),ptrauth_key_process_independent_data,
        ptrauth_blend_discriminator(object,kVptrDiscriminator)));
}
template <typename R,typename... A> static R call(void *object,unsigned slot,uint16_t diversity,A... args) {
    void **entry=vtableOf(object)+slot;
    void *function=ptrauth_auth_and_resign(*entry,ptrauth_key_function_pointer,ptrauth_blend_discriminator(entry,diversity),
        ptrauth_key_function_pointer,0);
    return reinterpret_cast<R (*)(void *,A...)>(function)(object,args...);
}
#else
template <typename R,typename... A> static R call(void *object,unsigned slot,uint16_t,A... args) {
    return reinterpret_cast<R (*)(void *,A...)>((*reinterpret_cast<uintptr_t **>(object))[slot])(object,args...);
}
enum : uint16_t {kDivDispatch=0,kDivGetType=0,kDivGetInteger=0,kDivSetInteger=0,kDivGetFixed=0};
#endif
// One finger event; true when it now carries the bit.
static bool mark(void *child) {
    if(call<uint32_t,IOOptionBits>(child,kGetType,kDivGetType,0)!=kDigitizer)return false;   // the scan-time vendor child
    const uint32_t index=(uint32_t)call<int32_t,uint32_t,IOOptionBits>(child,kGetInteger,kDivGetInteger,kIndex,0);
    if(index>=kContacts) {native_touch_edge_stats[3]=native_touch_edge_stats[3]+1;return false;}
    const uint32_t mask=(uint32_t)call<int32_t,uint32_t,IOOptionBits>(child,kGetInteger,kDivGetInteger,kMask,0);
    const bool touch=call<int32_t,uint32_t,IOOptionBits>(child,kGetInteger,kDivGetInteger,kTouch,0)!=0;
    if((mask&kMaskTouch) && touch) {   // the contact begins: its position now decides
        const int32_t x=call<int32_t,uint32_t,IOOptionBits>(child,kGetFixed,kDivGetFixed,kX,0),y=call<int32_t,uint32_t,IOOptionBits>(child,kGetFixed,kDivGetFixed,kY,0);
        fromEdge[index]=x<kEdgeX || x>65536-kEdgeX || y<kEdgeY || y>65536-kEdgeY;
        native_touch_edge_stats[1]=native_touch_edge_stats[1]+1;
        if(fromEdge[index])native_touch_edge_stats[2]=native_touch_edge_stats[2]+1;
    }
    const bool edged=fromEdge[index];
    if(edged)call<void,uint32_t,int32_t,IOOptionBits>(child,kSetInteger,kDivSetInteger,kMask,(int32_t)(mask|kFromEdgeTip),0);
    if(!touch && (mask&kMaskTouch))fromEdge[index]=false;   // the lift keeps the bit; the next contact with this index starts fresh
    return edged;
}
static void dispatch(IOService *self,OSObject *event,IOOptionBits options) {
    if(event && call<uint32_t,IOOptionBits>(event,kGetType,kDivGetType,0)==kDigitizer) {
        OSArray *children=*reinterpret_cast<OSArray **>(reinterpret_cast<uint8_t *>(event)+24);
        if(children && OSDynamicCast(OSArray,children) && children->getCount()) {
            // A collection (the driver's touch-screen dispatch): its mask is the union of its fingers', so it takes the bit as well.
            bool any=false;
            for(unsigned i=0;i<children->getCount();++i) {
                OSObject *child=children->getObject(i);
                if(child && child->metaCast("IOHIDEvent"))any|=mark(child);
                else native_touch_edge_stats[3]=native_touch_edge_stats[3]+1;
            }
            if(any) {
                const uint32_t mask=(uint32_t)call<int32_t,uint32_t,IOOptionBits>(event,kGetInteger,kDivGetInteger,kMask,0);
                call<void,uint32_t,int32_t,IOOptionBits>(event,kSetInteger,kDivSetInteger,kMask,(int32_t)(mask|kFromEdgeTip),0);
            }
        } else if(!children) mark(event);   // one transducer dispatched on its own
    }
#if __has_feature(ptrauth_calls)
    originalDispatch(self,event,options);
#else
    reinterpret_cast<void (*)(IOService *,OSObject *,IOOptionBits)>(originalDispatch)(self,event,options);
#endif
}
// This device's own event driver gets the wrapped copy; any other driver keeps the original table.
#if __has_feature(ptrauth_calls)
// The copy's slots are signed for their new addresses, each with its own discriminator. Those are Apple's: the diversity of each slot's
// authenticated fixup in 24A446's kernelcache (IOHIDEventDriver's vtable, 220 slots, IOHIDFamily-2238.120.5; ipsw kernel cpp --methods).
// They are not searched for: a kernel pointer's PAC has about 24 bits, so among 65536 discriminators a slot often has a second one whose
// signature for the old address is the same, and the first match found was then wrong for the copy (slot 214, 0xcca1: a PAC failure in
// IOHIDFamily and dead touch, untagged-31ec7a92ba). Every slot is checked against the original table before the copy is used; a table that
// is not this one (another OS build) is left alone. [0] the outcome (1 another class, 2 a slot that did not check out, 3 installed), [1]
// the number of slots copied (0 = not installed), [2] the first slot that did not check out (kSlots: none).
extern "C" {volatile uint32_t native_touch_edge_install[3];}
static const uint16_t kSlotDiversity[]={
    0x3771,0x56b7,0xbaa2,0x3607,0x2e4a,0x3a87,0x89a9,0xfffc,0xfc74,0x5635,0xbe60,0x32e5,
    0x9209,0x4a6a,0xedc5,0x5c68,0x6a10,0x7a2a,0xaf75,0x137e,0x0655,0x43aa,0x12e9,0x4578,
    0x4275,0xff53,0x1814,0x122e,0x13f6,0x1d35,0xacb1,0x7eb0,0x1262,0x82eb,0x164e,0x37a5,
    0xb659,0x6c51,0xa20f,0xb3b6,0x6bcb,0x5a20,0x5062,0x00d7,0x7c85,0x8a26,0x3539,0x688b,
    0x1e60,0x1955,0x0689,0xc256,0xa383,0xf021,0x1f0a,0xb4bb,0x8ffc,0xb5b9,0x8764,0x5d96,
    0x80d9,0x0c9c,0x5d0a,0xcbcc,0x617d,0x848a,0x2312,0x3540,0xc257,0x3025,0x9fc2,0x5038,
    0xc666,0x6cc3,0x550c,0xa19a,0xa51b,0x4577,0x573c,0x1a4e,0x6c3d,0xb049,0xc4b2,0xc90d,
    0x7d59,0x4897,0x3c68,0xb085,0x4529,0x639f,0xccfb,0x55eb,0xe933,0xaec3,0x5ec5,0x5219,
    0xc6b2,0x8a43,0x4a20,0xd9f2,0x981a,0xa27f,0xc4f9,0x6b87,0x60a1,0x7e78,0x36aa,0x86ef,
    0x9be9,0x7318,0x93b7,0x638e,0x61a6,0x9175,0x136b,0xdb58,0x4a31,0x0988,0x5393,0xabe0,
    0x0ad9,0x6c99,0xd52d,0xe213,0x308f,0xd78d,0x3a1d,0xa390,0x240b,0x1b89,0x8d3c,0x2652,
    0x7f14,0x0759,0x63c4,0x800f,0x9cc2,0x02ac,0x785f,0xcc6b,0x82cd,0x808e,0x37ce,0xa4c7,
    0xe8de,0xa343,0x4bc0,0xf8a6,0xac7f,0x7974,0xea1b,0x4b35,0x9eb4,0x595a,0x5b2b,0x699e,
    0x2b52,0xf40e,0x0ddb,0x0f88,0x8700,0x36c3,0x058e,0xf16e,0x3a71,0xda1e,0x10b6,0x8654,
    0x96c3,0x4cb5,0x19b8,0x6518,0x5717,0xd2bf,0x09fa,0xad91,0xd335,0x4902,0xae57,0xaad9,
    0x5299,0xe604,0x8660,0x0189,0xc3de,0x41f6,0x5c1e,0xb54e,0xef25,0x4bdd,0xefa8,0x9835,
    0xae71,0x67cf,0xa85e,0x7b4f,0x4abb,0xc0d0,0x1134,0x7eca,0xf128,0xc748,0xa49a,0xde1d,
    0x90ba,0xea29,0xce88,0xc62d,0x0078,0x0dce,0x454b,0xc58b,0xe23b,0x2684,0xcca1,0xfe11,
    0x69fc,0xaaca,0x6518,0x7547,
};
static constexpr unsigned kDriverSlots=sizeof(kSlotDiversity)/sizeof(kSlotDiversity[0]);
static_assert(kDriverSlots>kDispatch && kDriverSlots<=kSlots,"the dispatch slot lies in the table");
static void install(IORegistryEntry *driver) {
    if(originalDispatch || !driver)return;
    if(kSlotDiversity[kDispatch]!=kDivDispatch)return;
    // The table fits these classes only, each checked in 24A446's kernelcache to have exactly these 220 slots with these discriminators:
    // IOHIDEventDriver, and AppleUserHIDEventService, its subclass that drives this device (the user-space HID driver's service). Any
    // other subclass may have slots past the table, which a copy of this size would lose.
    const OSMetaClass *meta=driver->getMetaClass();
    const char *name=meta?meta->getClassName():nullptr;
    if(!name || (strcmp(name,"IOHIDEventDriver") && strcmp(name,"AppleUserHIDEventService"))) {native_touch_edge_install[0]=1;return;}
    void **table=vtableOf(driver);
    void **copy=static_cast<void **>(IOMalloc(kDriverSlots*sizeof(void *)));
    if(!copy)return;
    unsigned copied=0;
    native_touch_edge_install[2]=kSlots;
    for(unsigned i=0;i<kDriverSlots;++i) {
        void *entry=table[i];
        void *function=entry?ptrauth_strip(entry,ptrauth_key_function_pointer):nullptr;
        if(!entry || ptrauth_sign_unauthenticated(function,ptrauth_key_function_pointer,
               ptrauth_blend_discriminator(&table[i],kSlotDiversity[i]))!=entry) {
            native_touch_edge_install[2]=i;copied=0;break;
        }
        if(i==kDispatch) {
            originalDispatch=reinterpret_cast<void (*)(IOService *,OSObject *,IOOptionBits)>(
                ptrauth_sign_unauthenticated(function,ptrauth_key_function_pointer,0));
            function=ptrauth_strip(reinterpret_cast<void *>(&dispatch),ptrauth_key_function_pointer);
        }
        copy[i]=ptrauth_sign_unauthenticated(function,ptrauth_key_function_pointer,ptrauth_blend_discriminator(&copy[i],kSlotDiversity[i]));
        copied=i+1;
    }
    native_touch_edge_install[1]=copied;
    if(copied!=kDriverSlots || !originalDispatch) {
        native_touch_edge_install[0]=2;originalDispatch=nullptr;IOFree(copy,kDriverSlots*sizeof(void *));return;
    }
    native_touch_edge_install[0]=3;
    __asm__ volatile("dmb ish":::"memory");
    *reinterpret_cast<void **>(driver)=ptrauth_sign_unauthenticated(copy,ptrauth_key_process_independent_data,
        ptrauth_blend_discriminator(driver,kVptrDiscriminator));
    native_touch_edge_stats[0]=1;
}
#else
static void install(IORegistryEntry *driver) {
    if(originalDispatch || !driver)return;
    uintptr_t *table=*reinterpret_cast<uintptr_t **>(driver);
    uintptr_t *copy=static_cast<uintptr_t *>(IOMalloc(kSlots*sizeof(uintptr_t)));
    if(!copy)return;
    memcpy(copy,table,kSlots*sizeof(uintptr_t));
    originalDispatch=copy[kDispatch];copy[kDispatch]=(uintptr_t)&dispatch;
    __asm__ volatile("dmb ish":::"memory");
    *reinterpret_cast<uintptr_t **>(driver)=copy;
    native_touch_edge_stats[0]=1;
}
#endif
#endif
}  // namespace edge
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
static const unsigned char penDescriptor[] = {
    0x05,0x0d,0x09,0x02,0xa1,0x01,0x85,0x04, // Digitizer / Pen, report 4
    0x09,0x20,0xa1,0x00,                     // Physical stylus
    0x09,0x32,0x09,0x42,0x09,0x44,0x09,0x5a, // Range, tip, two barrel switches
    0x15,0x00,0x25,0x01,0x75,0x01,0x95,0x04,0x81,0x02,0x75,0x04,0x95,0x01,0x81,0x03,
    0x05,0x01,0x09,0x30,0x09,0x31,0x15,0x00,0x26,0xff,0x7f,0x75,0x10,0x95,0x02,0x81,0x02,
    0x05,0x0d,0x09,0x30,0x26,0xff,0x1f,0x95,0x01,0x81,0x02, // Pressure
    0x09,0x3d,0x09,0x3e,0x15,0xba,0x25,0x46,0x75,0x08,0x95,0x02,0x81,0x02,
    0xc0,0xc0
};
class NativeHidInput;
static NativeHidInput *keyboardDevice;
static NativeHidInput *penDevice;
static NativeHidInput *penPointerDevice;
static unsigned penMotionOptions=PEN_MOTION_DEFAULT_V3;
static unsigned penKeymapOptions=0;
extern "C" void native_hid_pen_keymap_ready(unsigned value) {
    __atomic_store_n(&penKeymapOptions,value,__ATOMIC_RELEASE);
}
extern "C" bool native_hid_pen_options_valid(unsigned value) {
    return penMotion::valid(value) || pen_motion_legacy(value)!=0;
}
extern "C" unsigned native_hid_pen_options(unsigned value,bool write) {
    if(write && !penMotion::valid(value))value=pen_motion_legacy(value);
    if(write && penMotion::valid(value))__atomic_store_n(&penMotionOptions,value,__ATOMIC_RELEASE);
    return __atomic_load_n(&penMotionOptions,__ATOMIC_ACQUIRE);
}
static uint64_t penNowUs() {
    uint64_t ns;absolutetime_to_nanoseconds(mach_absolute_time(),&ns);return ns/1000;
}
struct PenPointerSample {unsigned x,y;bool range,contact,scroll,rightBtn,middleBtn,keepPos;};
struct PenShortcutPayload {uint8_t mods,key;};
// Keep coordinates and 3 buttons (Left/Right/Middle) in one absolute pointer
// report so dragging, right-click, middle-click and wheel stay serialized.
static const unsigned char penPointerDescriptor[] = {
    0x05,0x01,0x09,0x02,0xa1,0x01,0x09,0x01,0xa1,0x00,
    0x05,0x09,0x19,0x01,0x29,0x03,0x15,0x00,0x25,0x01,0x75,0x01,0x95,0x03,0x81,0x02,
    0x75,0x05,0x95,0x01,0x81,0x03,
    0x05,0x01,0x09,0x30,0x09,0x31,0x15,0x00,0x26,0xff,0x7f,0x75,0x10,0x95,0x02,0x81,0x02,
    0x09,0x38,0x15,0x81,0x25,0x7f,0x75,0x08,0x95,0x01,0x81,0x06, // Relative wheel
    0xc0,0xc0
};
static bool penShortcutForMode(unsigned mode, uint8_t &mods, uint8_t &key) {
    // USB HID keyboard modifiers: LShift=0x02, LGUI(Cmd)=0x08.
    switch (mode) {
    case PEN_KEY_SCREENSHOT: mods = 0x0a; key = 0x21; return true; // Cmd+Shift+4
    case PEN_KEY_UNDO:       mods = 0x08; key = 0x1d; return true; // Cmd+Z
    case PEN_KEY_REDO:       mods = 0x0a; key = 0x1d; return true; // Cmd+Shift+Z
    case PEN_KEY_COPY:       mods = 0x08; key = 0x06; return true; // Cmd+C
    case PEN_KEY_PASTE:      mods = 0x08; key = 0x19; return true; // Cmd+V
    case PEN_KEY_SPOTLIGHT:  mods = 0x08; key = 0x2c; return true; // Cmd+Space
    case PEN_KEY_ERASER:     mods = 0x00; key = 0x08; return true; // E
    case PEN_KEY_BRUSH:      mods = 0x00; key = 0x05; return true; // B
    default: return false;
    }
}
#if defined(NATIVE_HID_SOURCE_API) && NATIVE_HID_SOURCE_API
// Direct kernel observer for Xiaomi Focus Pen (0x22:0x4d80) and compatible Xiaomi
// BLE stylus IOHIDUserDevices (e.g. Smart Pen Gen 2 discovery/fallback).
// Reads Report 5 / Tip-Pressure and Keyboard side/focus-key elements serialized via
// the device's own IOWorkLoop (no exclusive IOHIDInterface::open, no userland TCC).
namespace penBle {
constexpr unsigned kMaxDevices = 4;
constexpr uint32_t kVendorId = 0x22;
constexpr uint32_t kVendorIdXiaomiSig = 0x038f;
constexpr uint32_t kVendorIdXiaomiUsb = 0x2717;
constexpr uint32_t kProductId = 0x4d80;
constexpr uint32_t kUsagePageKeyboard = 7;
constexpr uint32_t kUsagePageDigitizer = 0x0d;
constexpr uint32_t kUsageTipPressure = 0x30;
constexpr uint32_t kUsageSideKeyA = 0x4e; // Page Down (near tip)
constexpr uint32_t kUsageSideKeyB = 0x4b; // Page Up (near tail)
constexpr uint32_t kUsageFocusKey = 0x6e; // F19 (top dot / focus key)
constexpr uint64_t kPressureTimeoutNs = 500000000ull;

struct Slot {
    IOHIDDevice *device;
    IOHIDElement *report5;
    IOHIDElement *keyA;
    IOHIDElement *keyB;
    IOHIDElement *keyFocus;
    uint64_t lastReportTs;
    uint32_t vid;
    uint32_t pid;
    uint32_t pressureReportId;
    uint32_t pressureLogicalMax;
    bool isFocusPen;
};

struct ReadState {
    IOHIDElement *report5;
    IOHIDElement *keyA;
    IOHIDElement *keyB;
    IOHIDElement *keyFocus;
    uint32_t pressureReportId;
    uint32_t pressureLogicalMax;
    bool isFocusPen;
    bool hasPressure;
    uint32_t pressure;
    uint64_t timestamp;
    uint32_t buttons;
};

static IOLock *gLock;
static IONotifier *gMatchNotifier;
static IONotifier *gTermNotifier;
static Slot gSlots[kMaxDevices];
static unsigned gSlotCount;
static uint64_t gTotalReports;
static uint64_t gLastReportTs;
static uint32_t gLastPressure;
static uint32_t gLastButtons;
static uint32_t gLastVid;
static uint32_t gLastPid;
static uint64_t gTimeoutTicks;

static IOHIDElement *asElement(OSObject *obj) {
    return obj && obj->metaCast("IOHIDElement") ? static_cast<IOHIDElement *>(obj) : nullptr;
}
static IOHIDDevice *asHidDevice(IOService *svc) {
    return svc && svc->metaCast("IOHIDDevice") ? static_cast<IOHIDDevice *>(svc) : nullptr;
}
static bool containsInsensitive(const char *hay, const char *needle) {
    if (!hay || !needle || !*needle) return false;
    for (const char *p = hay; *p; ++p) {
        const char *a = p, *b = needle;
        while (*a && *b) {
            char ca = (*a >= 'A' && *a <= 'Z') ? static_cast<char>(*a - 'A' + 'a') : *a;
            char cb = (*b >= 'A' && *b <= 'Z') ? static_cast<char>(*b - 'A' + 'a') : *b;
            if (ca != cb) break;
            ++a; ++b;
        }
        if (!*b) return true;
    }
    return false;
}
static bool isFocusPenBle(IOHIDDevice *device, uint32_t *vidOut, uint32_t *pidOut, bool *isFocusOut) {
    if (!device) return false;
    OSObject *vidObj = device->copyProperty("VendorID");
    OSObject *pidObj = device->copyProperty("ProductID");
    OSObject *trObj = device->copyProperty("Transport");
    OSObject *prodObj = device->copyProperty("Product");
    OSNumber *vid = OSDynamicCast(OSNumber, vidObj);
    OSNumber *pid = OSDynamicCast(OSNumber, pidObj);
    OSString *tr = OSDynamicCast(OSString, trObj);
    OSString *prod = OSDynamicCast(OSString, prodObj);
    bool ok = false;
    bool focus = false;
    uint32_t v = 0, p = 0;
    if (vid && pid && tr &&
        (tr->isEqualTo("Bluetooth") || tr->isEqualTo("Bluetooth Low Energy"))) {
        v = vid->unsigned32BitValue();
        p = pid->unsigned32BitValue();
        if (v == kVendorId && p == kProductId) {
            ok = true;
            focus = true;
        } else if (v == kVendorId) {
            ok = true;
        } else if ((v == kVendorIdXiaomiSig || v == kVendorIdXiaomiUsb) && prod) {
            const char *name = prod->getCStringNoCopy();
            if (containsInsensitive(name, "pen") || containsInsensitive(name, "stylus")) ok = true;
        }
    }
    if (ok) {
        if (vidOut) *vidOut = v;
        if (pidOut) *pidOut = p;
        if (isFocusOut) *isFocusOut = focus;
    }
    OSSafeReleaseNULL(prodObj);
    OSSafeReleaseNULL(trObj);
    OSSafeReleaseNULL(pidObj);
    OSSafeReleaseNULL(vidObj);
    return ok;
}
static void findTipPressure(OSArray *elements, unsigned depth, IOHIDElement *&tipElem) {
    if (!elements || depth > 8 || tipElem) return;
    const unsigned count = elements->getCount();
    for (unsigned i = 0; i < count && !tipElem; ++i) {
        IOHIDElement *elem = asElement(elements->getObject(i));
        if (!elem) continue;
        if (elem->getUsagePage() == kUsagePageDigitizer && elem->getUsage() == kUsageTipPressure) {
            tipElem = elem;
            tipElem->retain();
            return;
        }
        if (OSArray *children = elem->getChildElements()) findTipPressure(children, depth + 1, tipElem);
    }
}
static void findKeyboardKeys(OSArray *elements, unsigned depth,
                             IOHIDElement *&keyA, IOHIDElement *&keyB, IOHIDElement *&keyFocus) {
    if (!elements || depth > 8 || (keyA && keyB && keyFocus)) return;
    const unsigned count = elements->getCount();
    for (unsigned i = 0; i < count && !(keyA && keyB && keyFocus); ++i) {
        IOHIDElement *elem = asElement(elements->getObject(i));
        if (!elem) continue;
        if (elem->getUsagePage() == kUsagePageKeyboard) {
            const uint32_t usage = elem->getUsage();
            if (usage == kUsageSideKeyA && !keyA) { keyA = elem; keyA->retain(); }
            else if (usage == kUsageSideKeyB && !keyB) { keyB = elem; keyB->retain(); }
            else if (usage == kUsageFocusKey && !keyFocus) { keyFocus = elem; keyFocus->retain(); }
        }
        if (OSArray *children = elem->getChildElements()) findKeyboardKeys(children, depth + 1, keyA, keyB, keyFocus);
    }
}
static void releaseSlot(Slot &slot) {
    OSSafeReleaseNULL(slot.report5);
    OSSafeReleaseNULL(slot.keyA);
    OSSafeReleaseNULL(slot.keyB);
    OSSafeReleaseNULL(slot.keyFocus);
    OSSafeReleaseNULL(slot.device);
    slot.lastReportTs = 0;
    slot.vid = 0;
    slot.pid = 0;
    slot.pressureReportId = 0;
    slot.pressureLogicalMax = 0;
    slot.isFocusPen = false;
}
static bool onMatched(void *, void *, IOService *service, IONotifier *) {
    IOHIDDevice *device = asHidDevice(service);
    uint32_t vid = 0, pid = 0;
    bool focusPen = false;
    if (!isFocusPenBle(device, &vid, &pid, &focusPen)) return true;
    IOHIDElement *report5 = nullptr;
    IOHIDElement *keyA = nullptr;
    IOHIDElement *keyB = nullptr;
    IOHIDElement *keyFocus = nullptr;
    uint32_t pressureReportId = 0;
    uint32_t pressureLogicalMax = 8191u;
    if (OSObject *raw = device->copyProperty(kIOHIDInputReportElementsKey)) {
        if (OSArray *arr = OSDynamicCast(OSArray, raw)) {
            for (unsigned i = 0; i < arr->getCount(); ++i) {
                IOHIDElement *elem = asElement(arr->getObject(i));
                if (elem && elem->getReportID() == 5) {
                    report5 = elem;
                    report5->retain();
                    pressureReportId = 5;
                    break;
                }
            }
        }
        raw->release();
    }
    if (OSObject *raw = device->copyProperty(kIOHIDElementKey)) {
        if (OSArray *arr = OSDynamicCast(OSArray, raw)) {
            findKeyboardKeys(arr, 0, keyA, keyB, keyFocus);
            if (!focusPen && !report5) {
                findTipPressure(arr, 0, report5);
                if (report5) {
                    pressureReportId = report5->getReportID();
                    const uint32_t lmax = report5->getLogicalMax();
                    pressureLogicalMax = (lmax >= 255u && lmax <= 65535u) ? lmax : 4095u;
                }
            }
        }
        raw->release();
    }
    IOLog("[sheng-pen-ble] matched vid=0x%x pid=0x%x focus=%u pRpt=%u lmax=%u keys=%u/%u/%u\n",
          vid, pid, focusPen ? 1u : 0u, pressureReportId, pressureLogicalMax,
          keyA ? 1u : 0u, keyB ? 1u : 0u, keyFocus ? 1u : 0u);
    if (!report5 && !keyA && !keyB && !keyFocus) {
        IOLockLock(gLock);
        gLastVid = vid;
        gLastPid = pid;
        IOLockUnlock(gLock);
        return true;
    }
    IOLockLock(gLock);
    gLastVid = vid;
    gLastPid = pid;
    bool exists = false;
    for (unsigned i = 0; i < gSlotCount; ++i) {
        if (gSlots[i].device == device) { exists = true; break; }
    }
    if (!exists && gSlotCount < kMaxDevices) {
        device->retain();
        gSlots[gSlotCount++] = {device, report5, keyA, keyB, keyFocus, 0,
                                vid, pid, pressureReportId, pressureLogicalMax, focusPen};
        report5 = keyA = keyB = keyFocus = nullptr;
    }
    IOLockUnlock(gLock);
    OSSafeReleaseNULL(report5);
    OSSafeReleaseNULL(keyA);
    OSSafeReleaseNULL(keyB);
    OSSafeReleaseNULL(keyFocus);
    return true;
}
static bool onTerminated(void *, void *, IOService *service, IONotifier *) {
    IOHIDDevice *device = asHidDevice(service);
    if (!device || !gLock) return true;
    Slot removed = {};
    bool found = false;
    IOLockLock(gLock);
    for (unsigned i = 0; i < gSlotCount; ++i) {
        if (gSlots[i].device == device) {
            removed = gSlots[i];
            gSlots[i] = gSlots[--gSlotCount];
            gSlots[gSlotCount] = {};
            found = true;
            break;
        }
    }
    if (!gSlotCount) { gLastPressure = 0; gLastButtons = 0; }
    IOLockUnlock(gLock);
    if (found) releaseSlot(removed);
    return true;
}
static IOReturn readDeviceAction(OSObject *, void *arg0, void *, void *, void *) {
    auto *state = static_cast<ReadState *>(arg0);
    if (!state) return kIOReturnBadArgument;
    if (state->report5) {
        const uint64_t ts = state->report5->getTimeStamp();
        if (state->pressureReportId == 5) {
            if (OSData *data = state->report5->getDataValue()) {
                uint32_t value = 0;
                if (sheng_pen_ble_decode_pressure(5, static_cast<const uint8_t *>(data->getBytesNoCopy()),
                                                  data->getLength(), &value)) {
                    state->hasPressure = true;
                    state->pressure = value;
                    state->timestamp = ts;
                }
            }
        } else {
            const uint32_t raw = state->report5->getValue();
            const uint32_t lmax = state->pressureLogicalMax ? state->pressureLogicalMax : 4095u;
            uint32_t scaled = (raw >= lmax) ? 8191u : (raw * 8191u) / lmax;
            if (scaled > 8191u) scaled = 8191u;
            state->hasPressure = true;
            state->pressure = scaled;
            state->timestamp = ts;
        }
    }
    if (state->keyA && state->keyA->getValue() != 0) state->buttons |= 1u;
    if (state->keyB && state->keyB->getValue() != 0) state->buttons |= 2u;
    if (state->keyFocus && state->keyFocus->getValue() != 0) state->buttons |= 4u;
    return kIOReturnSuccess;
}
static void start() {
    if (gLock) return;
    gLock = IOLockAlloc();
    if (!gLock) return;
    nanoseconds_to_absolutetime(kPressureTimeoutNs, &gTimeoutTicks);
    OSDictionary *matching = IOService::serviceMatching("IOHIDUserDevice");
    if (!matching) return;
    gMatchNotifier = IOService::addMatchingNotification(gIOMatchedNotification, matching, onMatched, nullptr, nullptr, 0);
    gTermNotifier = IOService::addMatchingNotification(gIOTerminatedNotification, matching, onTerminated, nullptr, nullptr, 0);
    matching->release();
}
static void stop() {
    if (gMatchNotifier) { gMatchNotifier->remove(); gMatchNotifier = nullptr; }
    if (gTermNotifier) { gTermNotifier->remove(); gTermNotifier = nullptr; }
    if (!gLock) return;
    Slot copy[kMaxDevices] = {};
    unsigned count = 0;
    IOLockLock(gLock);
    count = gSlotCount;
    for (unsigned i = 0; i < count; ++i) { copy[i] = gSlots[i]; gSlots[i] = {}; }
    gSlotCount = 0;
    gLastPressure = 0; gLastButtons = 0;
    IOLockUnlock(gLock);
    for (unsigned i = 0; i < count; ++i) releaseSlot(copy[i]);
}
static unsigned sample(uint32_t *outPressure, uint64_t *outTime, uint32_t *outButtons,
                       uint64_t *outReports, uint64_t *outLastTs) {
    if (!gLock) {
        if (outPressure) *outPressure = 0;
        if (outTime) *outTime = 0;
        if (outButtons) *outButtons = 0;
        if (outReports) *outReports = 0;
        if (outLastTs) *outLastTs = 0;
        return 0;
    }
    Slot local[kMaxDevices] = {};
    unsigned count = 0;
    IOLockLock(gLock);
    count = gSlotCount;
    for (unsigned i = 0; i < count; ++i) {
        local[i] = gSlots[i];
        if (local[i].device) local[i].device->retain();
        if (local[i].report5) local[i].report5->retain();
        if (local[i].keyA) local[i].keyA->retain();
        if (local[i].keyB) local[i].keyB->retain();
        if (local[i].keyFocus) local[i].keyFocus->retain();
    }
    IOLockUnlock(gLock);
    uint32_t pressure = 0, buttons = 0;
    uint64_t bestTs = 0;
    bool gotPressure = false;
    for (unsigned i = 0; i < count; ++i) {
        IOWorkLoop *wl = local[i].device ? local[i].device->getWorkLoop() : nullptr;
        if (!wl) continue;
        ReadState st = {local[i].report5, local[i].keyA, local[i].keyB, local[i].keyFocus,
                        local[i].pressureReportId, local[i].pressureLogicalMax, local[i].isFocusPen,
                        false, 0, 0, 0};
        if (wl->runAction(&readDeviceAction, local[i].device, &st) == kIOReturnSuccess) {
            buttons |= st.buttons;
            if (st.hasPressure && (!gotPressure || st.timestamp >= bestTs)) {
                gotPressure = true;
                pressure = st.pressure;
                bestTs = st.timestamp;
            }
        }
    }
    IOLockLock(gLock);
    if (gotPressure && bestTs && bestTs != gLastReportTs) {
        ++gTotalReports;
        gLastReportTs = bestTs;
    }
    if (gotPressure) gLastPressure = pressure;
    else if (!count) gLastPressure = 0;
    gLastButtons = count ? buttons : 0;
    const uint64_t reports = gTotalReports;
    const uint64_t lastTs = gLastReportTs;
    IOLockUnlock(gLock);
    for (unsigned i = 0; i < count; ++i) releaseSlot(local[i]);
    if (outPressure) *outPressure = gotPressure ? pressure : 0;
    if (outTime) *outTime = gotPressure ? bestTs : 0;
    if (outButtons) *outButtons = count ? buttons : 0;
    if (outReports) *outReports = reports;
    if (outLastTs) *outLastTs = lastTs;
    return count;
}
} // namespace penBle
#endif
#endif

class NativeHidInput : public IOHIDDevice {
    OSDeclareDefaultStructors(NativeHidInput)
    IOWorkLoop *inputLoop=nullptr;
    IOTimerEventSource *timer=nullptr;
    bool down=false;
    uint8_t buttons=0;   // report 2 bits held by the hardware buttons
    bool touchEnabled=false;
    // The digitizer is a separate service from the keyboard: backboardd matches digitizers by primary usage page/usage
    // (Digitizer/Touch Screen) and the Built-In flag, which a combined keyboard-first descriptor would not provide.
    bool touchOnly=false;
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
    bool penOnly=false;
    bool penPointerOnly=false;
    uint8_t penButtonMask=0;
    bool penPointerPositionValid=false;
    unsigned penPointerX=0,penPointerY=0;
    bool penScrollActive=false;
    penMotion::Scroll penScroll;
    penMotion::Filter penFilter;
    bool penDigitizerScroll=false;
    int penAnchorX=0,penAnchorY=0;
    IOTimerEventSource *penActionTimer=nullptr;
    uint32_t penPrevButtons=0;
    bool penAuxRight=false,penAuxMiddle=false;
    static IOReturn shortcutAction(OSObject *owner,void *payload,void *,void *,void *) {
        auto *self=static_cast<NativeHidInput *>(owner);
        const auto *sc=static_cast<const PenShortcutPayload *>(payload);
        if(!self || !sc || !self->hasEventDriverCached())return kIOReturnNotReady;
        unsigned char down[]={1,sc->mods,0,sc->key,0,0,0,0,0};
        unsigned char up[]={1,0,0,0,0,0,0,0,0};
        auto *b1=IOBufferMemoryDescriptor::withBytes(down,sizeof down,kIODirectionNone);
        IOReturn r1=b1?self->submitReport(b1):kIOReturnNoMemory;
        OSSafeReleaseNULL(b1);
        auto *b2=IOBufferMemoryDescriptor::withBytes(up,sizeof up,kIODirectionNone);
        if(b2)self->submitReport(b2);
        OSSafeReleaseNULL(b2);
        return r1;
    }
    void sendShortcut(uint8_t mods,uint8_t key) {
        if(!inputLoop)return;
        PenShortcutPayload sc{mods,key};
        inputLoop->runAction(&NativeHidInput::shortcutAction,this,&sc);
    }
    static IOReturn penButtonAction(OSObject *owner,void *payload,void *,void *,void *) {
        auto *self=static_cast<NativeHidInput *>(owner);
        const auto *sample=static_cast<const PenPointerSample *>(payload);
        const bool keepPos=sample && sample->keepPos;
        const bool range=sample && sample->range;
        const bool scroll=!keepPos && range && sample->scroll;
        const bool left=keepPos?(self->penButtonMask&1u)!=0:(range && sample->contact && !scroll);
        const bool right=sample && sample->rightBtn && !scroll;
        const bool middle=sample && sample->middleBtn && !scroll;
        const uint8_t nextMask=static_cast<uint8_t>((left?1u:0u)|(right?2u:0u)|(middle?4u:0u));
        const unsigned x=(!keepPos && range && !(scroll && self->penScrollActive))?sample->x:self->penPointerX;
        const unsigned y=(!keepPos && range && !(scroll && self->penScrollActive))?sample->y:self->penPointerY;
        const int wheel=keepPos?0:self->penScroll.update(range?int(sample->y):0,penNowUs(),scroll,
            native_hid_pen_options(0,false));
        if(!keepPos && !range && !self->penButtonMask && !nextMask) {
            self->penScrollActive=false;self->penScroll.reset();
            return kIOReturnSuccess;
        }
        if(self->penPointerPositionValid && nextMask==self->penButtonMask &&
            x==self->penPointerX && y==self->penPointerY && scroll==self->penScrollActive && !wheel)return kIOReturnSuccess;
        unsigned char report[]={nextMask,
            static_cast<unsigned char>(x),static_cast<unsigned char>(x>>8),
            static_cast<unsigned char>(y),static_cast<unsigned char>(y>>8),static_cast<unsigned char>(wheel)};
        auto *buffer=IOBufferMemoryDescriptor::withBytes(report,sizeof report,kIODirectionNone);
        IOReturn result=buffer?self->submitReport(buffer):kIOReturnNoMemory;
        OSSafeReleaseNULL(buffer);
        if(result==kIOReturnSuccess) {
            self->penButtonMask=nextMask;self->penPointerX=x;self->penPointerY=y;
            self->penPointerPositionValid=true;
            if(!keepPos)self->penScrollActive=scroll;
        }
        return result;
    }
    static IOReturn penAction(OSObject *owner,void *payload,void *,void *,void *) {
        auto *self = static_cast<NativeHidInput *>(owner);
        if (!self->hasEventDriverCached()) return kIOReturnNotReady;
        auto *buffer = IOBufferMemoryDescriptor::withBytes(payload,10,kIODirectionNone);
        const IOReturn result = buffer ? self->submitReport(buffer) : kIOReturnNoMemory;
        OSSafeReleaseNULL(buffer);
        return result;
    }
#if defined(NATIVE_HID_SOURCE_API) && NATIVE_HID_SOURCE_API
    static void penActionTick(OSObject *owner,IOTimerEventSource *source) {
        auto *self=OSDynamicCast(NativeHidInput,owner);
        if(!self)return;
        uint32_t btns=0;
        const unsigned attached=penBle::sample(nullptr,nullptr,&btns,nullptr,nullptr);
        if(!attached) {
            self->penPrevButtons=0;
            if(self->penAuxRight || self->penAuxMiddle) {
                self->penAuxRight=self->penAuxMiddle=false;
                if(auto *pointer=__atomic_load_n(&penPointerDevice,__ATOMIC_ACQUIRE)) {
                    PenPointerSample sample{0,0,false,false,false,false,false,true};
                    pointer->inputLoop->runAction(&NativeHidInput::penButtonAction,pointer,&sample);
                }
            }
            source->setTimeoutMS(500);
            return;
        }
        const unsigned options=native_hid_pen_options(0,false);
        const bool mapped=options==__atomic_load_n(&penKeymapOptions,__ATOMIC_ACQUIRE);
        const uint32_t rising=btns & ~self->penPrevButtons;
        self->penPrevButtons=btns;
        if(mapped && rising) {
            auto *kbd=__atomic_load_n(&keyboardDevice,__ATOMIC_ACQUIRE);
            for(unsigned key=0;key<3;++key) {
                if(!(rising & (1u<<key)))continue;
                uint8_t mods=0,kc=0;
                if(kbd && penShortcutForMode(pen_motion_key_mode(options,key),mods,kc))kbd->sendShortcut(mods,kc);
            }
        }
        bool rightBtn=false,middleBtn=false;
        if(mapped) {
            for(unsigned key=0;key<3;++key) {
                if(!(btns & (1u<<key)))continue;
                const unsigned mode=pen_motion_key_mode(options,key);
                if(mode==PEN_KEY_RIGHT_CLICK)rightBtn=true;
                else if(mode==PEN_KEY_MIDDLE_CLICK)middleBtn=true;
            }
        }
        if(rightBtn!=self->penAuxRight || middleBtn!=self->penAuxMiddle) {
            self->penAuxRight=rightBtn;self->penAuxMiddle=middleBtn;
            if(auto *pointer=__atomic_load_n(&penPointerDevice,__ATOMIC_ACQUIRE)) {
                PenPointerSample sample{0,0,false,false,false,rightBtn,middleBtn,true};
                pointer->inputLoop->runAction(&NativeHidInput::penButtonAction,pointer,&sample);
            }
        }
        source->setTimeoutMS(25);
    }
#endif
#endif
    bool eventDriverFound=false;
    IOReturn submitReport(IOMemoryDescriptor *report) {
#if defined(NATIVE_HID_SOURCE_API) && NATIVE_HID_SOURCE_API
        return handleReport(report,kIOHIDReportTypeInput,0);
#else
        return handleReport(report,0,0);
#endif
    }
    uint32_t lastSeq=0;
    // Atomic mirror of whether any prevIds[] slot is currently active, checked lock-free in touchNotify.
    volatile uint32_t hasActiveSlots=0;
    // Fingers sent as down in the previous report; a vanished identifier gets one explicit tip-up report.
    int prevIds[TOUCH_FINGERS]={-1,-1,-1,-1,-1,-1,-1,-1,-1,-1};
    int prevX[TOUCH_FINGERS]={},prevY[TOUCH_FINGERS]={};
    bool touchRetry=false;
    static unsigned transformCoordinate(int value,int maximum) {
        if(value<0)value=0;if(value>=maximum)value=maximum-1;
        return (unsigned)((long long)value*32767/(maximum-1));
    }
    // One finger set to the event driver. The touch thread (kits/sheng/TouchProbe.cpp) calls touchNotify after it publishes a frame; there is no timer
    // watching the seqlock any more (it woke the work loop every 8 ms for nothing).
    static void touchNotify(void *context) {
        NativeHidInput *self=static_cast<NativeHidInput *>(context);
        if(!self || !self->inputLoop)return;
        if(__atomic_load_n(&native_touch_count,__ATOMIC_ACQUIRE)==0 &&
           !__atomic_load_n(&self->hasActiveSlots,__ATOMIC_ACQUIRE))return;
        self->inputLoop->runAction(&NativeHidInput::touchAction,self);
    }
    static IOReturn touchAction(OSObject *owner,void *,void *,void *,void *) {
        NativeHidInput *self=OSDynamicCast(NativeHidInput,owner);if(!self)return kIOReturnSuccess;
        self->touchSend();
        return kIOReturnSuccess;
    }
    void touchSend() {
        NativeHidInput *self=this;
        if(!self->hasEventDriverCached())return;
        uint32_t before=native_touch_seq;
        if((before&1) || before==self->lastSeq)return;
        __asm__ volatile("dmb ish":::"memory");
        const unsigned inputSlots=sizeof(native_touch_ids)/sizeof(native_touch_ids[0]);
        unsigned count=native_touch_count;if(count>inputSlots)count=inputSlots;
        int ids[inputSlots],xs[inputSlots],ys[inputSlots];
        for(unsigned i=0;i<count;++i){ids[i]=native_touch_ids[i];xs[i]=native_touch_xs[i];ys[i]=native_touch_ys[i];}
        __asm__ volatile("dmb ish":::"memory");
        if(native_touch_seq!=before)return;      // torn read: retry on next notify or tick
        // Sizes follow the axis maxima of the touch core: 30480 long, 20320 short, mapped to the same 0..32767 range.
        unsigned char report[1+TOUCH_FINGERS*6+1]={3};
        unsigned slot=0;
        int nextIds[TOUCH_FINGERS],nextX[TOUCH_FINGERS],nextY[TOUCH_FINGERS];
        // Identifiers that were down and are gone: tip up at the last known position. They are matched by identifier, not by slot:
        // the producer packs its fingers, so when one lifts the others move down a slot and a slot match would lift a finger still
        // down and leave the lifted one stuck.
        for(unsigned j=0;j<TOUCH_FINGERS;++j) {
            const int id=self->prevIds[j];
            if(id<0)continue;
            bool kept=false;
            for(unsigned i=0;i<count && !kept;++i)kept=ids[i]>=0 && (ids[i]&0xff)==(id&0xff);
            if(kept || slot>=TOUCH_FINGERS)continue;
            unsigned char *f=report+1+slot*6;
            f[0]=2;f[1]=(unsigned char)(id&0xff);   // tip up, valid
            f[2]=(unsigned char)self->prevX[j];f[3]=(unsigned char)(self->prevX[j]>>8);
            f[4]=(unsigned char)self->prevY[j];f[5]=(unsigned char)(self->prevY[j]>>8);
            ++slot;edge::native_touch_hid_multi[2]=edge::native_touch_hid_multi[2]+1;
        }
        unsigned downCount=0;
        for(unsigned pass=0;pass<2;++pass) {
            for(unsigned i=0;i<count && slot<TOUCH_FINGERS;++i) {
                if(ids[i]<0)continue;
                bool dup=false;
                for(unsigned k=0;k<downCount && !dup;++k)dup=(nextIds[k]&0xff)==(ids[i]&0xff);
                if(dup)continue;
                bool previouslyDown=false;
                for(unsigned j=0;j<TOUCH_FINGERS && !previouslyDown;++j)
                    previouslyDown=self->prevIds[j]>=0 && (ids[i]&0xff)==(self->prevIds[j]&0xff);
                if(previouslyDown!=(pass==0))continue;
                unsigned x=transformCoordinate(xs[i],30480),y=transformCoordinate(ys[i],20320);
                unsigned char *f=report+1+slot*6;
                f[0]=3;f[1]=(unsigned char)(ids[i]&0xff);f[2]=(unsigned char)x;f[3]=(unsigned char)(x>>8);f[4]=(unsigned char)y;f[5]=(unsigned char)(y>>8);
                nextIds[downCount]=ids[i];nextX[downCount]=(int)x;nextY[downCount]=(int)y;
                ++slot;++downCount;
            }
        }
        __atomic_store_n(&self->hasActiveSlots,downCount>0?1u:0u,__ATOMIC_RELEASE);
        if(downCount>=2)edge::native_touch_hid_multi[0]=edge::native_touch_hid_multi[0]+1;
        if(downCount>edge::native_touch_hid_multi[1])edge::native_touch_hid_multi[1]=downCount;
        if(!slot){self->lastSeq=before;self->touchRetry=false;return;}
        report[1+TOUCH_FINGERS*6]=(unsigned char)slot;
        IOBufferMemoryDescriptor *buffer=IOBufferMemoryDescriptor::withBytes(report,sizeof(report),kIODirectionNone);
        IOReturn result=buffer?self->submitReport(buffer):kIOReturnNoMemory;
        OSSafeReleaseNULL(buffer);
        if(result==kIOReturnSuccess) {
            self->lastSeq=before;
            self->touchRetry=false;
            for(unsigned j=0;j<TOUCH_FINGERS;++j) {
                self->prevIds[j]=j<downCount?nextIds[j]:-1;
                if(j<downCount){self->prevX[j]=nextX[j];self->prevY[j]=nextY[j];}
            }
        } else {
            self->touchRetry=true;
        }
        native_hid_input_observed(6,result);
        native_touch_hid_reports=native_touch_hid_reports+1;
    }
    // The button driver's thread calls buttonsNotify on every change of the pressed set.
    static void buttonsNotify(void *context,uint32_t mask) {
        NativeHidInput *self=static_cast<NativeHidInput *>(context);
        if(self && self->inputLoop)self->inputLoop->runAction(&NativeHidInput::buttonsAction,self,reinterpret_cast<void *>(uintptr_t(mask)));
    }
    static IOReturn buttonsAction(OSObject *owner,void *mask,void *,void *,void *) {
        NativeHidInput *self=OSDynamicCast(NativeHidInput,owner);if(!self)return kIOReturnSuccess;
        self->buttons=static_cast<uint8_t>(uintptr_t(mask)&0xe);
        if(!self->hasEventDriverCached())return kIOReturnSuccess;
        unsigned char report[]={2,static_cast<unsigned char>((self->down?1:0)|self->buttons)};
        IOBufferMemoryDescriptor *buffer=IOBufferMemoryDescriptor::withBytes(report,sizeof(report),kIODirectionNone);
        IOReturn result=buffer?self->submitReport(buffer):kIOReturnNoMemory;
        OSSafeReleaseNULL(buffer);
        native_hid_input_observed(4,result);
        return kIOReturnSuccess;
    }
    bool hasEventDriverCached() {
        if(!eventDriverFound) {
            IORegistryEntry *driver=eventDriver(this,4);
            eventDriverFound=driver!=nullptr;
            if(driver && (touchEnabled || touchOnly))edge::install(driver);
        }
        return eventDriverFound;
    }
    static bool hasEventDriver(IORegistryEntry *parent,unsigned depth) {return eventDriver(parent,depth)!=nullptr;}
    // The IOHIDEventDriver below this device, if one has attached.
    static IORegistryEntry *eventDriver(IORegistryEntry *parent,unsigned depth) {
        if(!depth)return nullptr;
        OSIterator *it=parent->getChildIterator(gIOServicePlane);if(!it)return nullptr;
        IORegistryEntry *found=nullptr;
        while(OSObject *child=it->getNextObject()) {
            IORegistryEntry *entry=OSDynamicCast(IORegistryEntry,child);
            if(!entry)continue;
            found=entry->metaCast("IOHIDEventDriver")?entry:eventDriver(entry,depth-1);
            if(found)break;
        }
        it->release();return found;
    }
    static void tick(OSObject *owner,IOTimerEventSource *source) {
        NativeHidInput *self=OSDynamicCast(NativeHidInput,owner);if(!self)return;
        native_hid_live_checkpoint(self);
        if(self->touchRetry)self->touchSend();
        if(self->touchOnly){source->setTimeoutMS(1000);return;}
        if(!self->down && !hasEventDriver(self,4)) {
            native_hid_input_observed(3,0);
            source->setTimeoutMS(1000);
            return;
        }
        native_hid_input_observed(3,1);
        if(!self->down && !native_hid_input_requested()) {source->setTimeoutMS(1000);return;}
        unsigned char report[]={2,static_cast<unsigned char>((self->down?0:1)|self->buttons)};
        IOBufferMemoryDescriptor *buffer=IOBufferMemoryDescriptor::withBytes(report,sizeof(report),kIODirectionNone);
        IOReturn result=buffer?self->submitReport(buffer):kIOReturnNoMemory;
        OSSafeReleaseNULL(buffer);
        native_hid_input_observed(self->down?5:4,result);
        // Always attempt release, even if down returned an error: input must
        // never be left pressed by an ambiguous report completion.
        if(!self->down) {self->down=true;source->setTimeoutMS(100);}
        else {self->down=false;source->setTimeoutMS(1000);}
    }
public:
    void setTouchOnly() {touchOnly=true;}
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
    void setPenOnly() {penOnly=true;}
    void setPenPointerOnly() {penPointerOnly=true;}
    bool sendPen(int x,int y,unsigned pressure,unsigned flags,int tx,int ty) {
        x = transformCoordinate(x,30480);
        y = transformCoordinate(y,20320);
        penFilter.update(x,y,penNowUs(),(native_hid_pen_options(0,false)>>13)&3u,(flags&1)!=0);
        const unsigned options=native_hid_pen_options(0,false);
        const unsigned rawButtons=(flags>>2)&7u;
        const bool mapped=options==__atomic_load_n(&penKeymapOptions,__ATOMIC_ACQUIRE);
        bool scroll=false,rightBtn=false,middleBtn=false;
        if((flags&1) && mapped) {
            for(unsigned key=0;key<3;++key) {
                if(!(rawButtons & (1u<<key)))continue;
                const unsigned mode=pen_motion_key_mode(options,key);
                if(mode==PEN_KEY_SCROLL)scroll=true;
                else if(mode==PEN_KEY_RIGHT_CLICK)rightBtn=true;
                else if(mode==PEN_KEY_MIDDLE_CLICK)middleBtn=true;
            }
        }
        const int pointerX=x,pointerY=y;
        const bool contact=(flags&3)==3 && pressure>0;
        auto *pointer=__atomic_load_n(&penPointerDevice,__ATOMIC_ACQUIRE);
        if(pointer && (contact || rightBtn || middleBtn) && !scroll) {
            // While the companion Mouse service holds Left/Right/Middle button,
            // keep the Digitizer silent so it does not move the cursor first
            // and zero out drag deltas in WindowServer.
            penAnchorX=x;penAnchorY=y;penDigitizerScroll=false;
            PenPointerSample sample{static_cast<unsigned>(pointerX),static_cast<unsigned>(pointerY),
                true,contact,false,rightBtn,middleBtn,false};
            return pointer->inputLoop->runAction(&NativeHidInput::penButtonAction,pointer,
                &sample) == kIOReturnSuccess;
        }
        if(scroll && penDigitizerScroll) {x=penAnchorX;y=penAnchorY;}
        else {penAnchorX=x;penAnchorY=y;}
        penDigitizerScroll=scroll;
        const unsigned digitizerFlags=scroll?(flags&~30u):(flags&~28u);
        const unsigned digitizerPressure=scroll?0:pressure;
        unsigned char report[] = {4, (unsigned char)digitizerFlags, (unsigned char)x, (unsigned char)(x>>8),
            (unsigned char)y, (unsigned char)(y>>8), (unsigned char)digitizerPressure,
            (unsigned char)(digitizerPressure>>8), (unsigned char)tx, (unsigned char)ty};
        if(pointer) {
            // Release any held pointer button before Digitizer resumes hover or
            // scroll reports, avoiding an interleaved MouseMoved before MouseUp.
            PenPointerSample sample{static_cast<unsigned>(pointerX),static_cast<unsigned>(pointerY),
                (flags&1)!=0,false,scroll,false,false,false};
            pointer->inputLoop->runAction(&NativeHidInput::penButtonAction,pointer,&sample);
        }
        return inputLoop->runAction(&NativeHidInput::penAction,this,report) == kIOReturnSuccess;
    }
#endif
    IOWorkLoop *getWorkLoop() const override {return inputLoop;}
    OSString *newTransportString() const override {
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
        if (penOnly || penPointerOnly) return OSString::withCString("SPI");
#endif
        return OSString::withCString(touchOnly?"SPI":"Virtual");
    }
    OSString *newProductString() const override {
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
        if (penOnly) return OSString::withCString("Sheng Focus Pen Digitizer");
        if (penPointerOnly) return OSString::withCString("Sheng Focus Pen Contact");
#endif
        return OSString::withCString(touchOnly?"Offline touch digitizer":"Offline HID input probe");
    }
    IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override {
        if(!out)return kIOReturnBadArgument;
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
        if (penPointerOnly) {
            *out=IOBufferMemoryDescriptor::withBytes(penPointerDescriptor,sizeof penPointerDescriptor,kIODirectionNone);
            return *out?kIOReturnSuccess:kIOReturnNoMemory;
        }
        if (penOnly) {
            *out = IOBufferMemoryDescriptor::withBytes(penDescriptor,sizeof penDescriptor,kIODirectionNone);
            return *out ? kIOReturnSuccess : kIOReturnNoMemory;
        }
#endif
        unsigned char combined[sizeof(descriptor)+sizeof(touchDescriptor)];
        size_t size;
        if(touchOnly){size=sizeof(touchDescriptor);memcpy(combined,touchDescriptor,size);}
        else{
            size=sizeof(descriptor);memcpy(combined,descriptor,size);
            // Default: one device, keyboard collection first, digitizer second (the arrangement whose event driver
            // and user client attach on hardware); the separate digitizer device is the opt-in touch-split.
            if(touchEnabled){memcpy(combined+size,touchDescriptor,sizeof(touchDescriptor));size+=sizeof(touchDescriptor);}
        }
        *out=IOBufferMemoryDescriptor::withBytes(combined,size,kIODirectionNone);
        return *out?kIOReturnSuccess:kIOReturnNoMemory;
    }
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
    // The built-in display's container UUID, made as NativeLegacyDisplay::containerID makes it: FNV-1a of /chosen/unique-chip-id, then of
    // the label, twice; name-based version bits, RFC 4122 variant.
    void publishContainerID() {
        uint64_t seed=0;
        if(IORegistryEntry *chosen=IORegistryEntry::fromPath("/chosen",gIODTPlane)) {
            OSData *id=OSDynamicCast(OSData,chosen->getProperty("unique-chip-id"));
            if(id && id->getLength()>=sizeof(seed))memcpy(&seed,id->getBytesNoCopy(),sizeof(seed));
            chosen->release();
        }
        static const char label[]="builtin-display-container";
        uint8_t u[16];uint64_t h=0xcbf29ce484222325ull;
        for(unsigned i=0;i<8;++i)h=(h^((seed>>(8*i))&0xff))*0x100000001b3ull;
        for(unsigned half=0;half<2;++half) {
            for(const char *c=label;*c;++c)h=(h^(uint8_t)*c)*0x100000001b3ull;
            h=(h^half)*0x100000001b3ull;
            for(unsigned i=0;i<8;++i)u[half*8+i]=(uint8_t)(h>>(8*i));
        }
        u[6]=(uint8_t)((u[6]&0x0f)|0x50);u[8]=(uint8_t)((u[8]&0x3f)|0x80);
        char text[37];
        snprintf(text,sizeof(text),"%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",u[0],u[1],u[2],u[3],u[4],u[5],u[6],u[7],
                 u[8],u[9],u[10],u[11],u[12],u[13],u[14],u[15]);
        setProperty("kUSBContainerID",text);
        // WindowServer's digitizer listener (WSHIDDisplayEventListener::handle_digitizer_added) reads the service's "displayUUID" string
        // and looks the display up by it; the framebuffer publishes the same UUID as IOMFBUUID (NativeLegacyDisplay). Without the
        // property: "digitizer service has no usable displayUUID property; treating as no digitizer added" (macOS run41).
        setProperty("displayUUID",text);
    }
#endif
    bool start(IOService *provider) override {
        inputLoop=IOWorkLoop::workLoop();if(!inputLoop)return false;
        // Request the normal generic HID event personality for this owned
        // keyboard. This is a matching property, not a client entitlement.
        if(!setProperty("HIDDefaultBehavior",true))return false;
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
        if (penPointerOnly) {
            if(!setProperty("Built-In",true) || !IOHIDDevice::start(provider))return false;
            retain(); __atomic_store_n(&penPointerDevice,this,__ATOMIC_RELEASE);
            return true;
        }
        if (penOnly) {
            setProperty("Built-In",true);
            setProperty("DisplayIntegrated",true);
            // A single macOS stylus uses the tablet path, which preserves tip
            // pressure and maps Tip Switch to the primary pointer button.
            // Collection dispatch is for the separate multi-finger device.
            if (!setProperty("DigitizerCollectionDispatch",false)) return false;
            // Apple defaults this service threshold to 75 percent, which
            // suppresses ordinary light pen contact. Contact is already gated
            // by the real BLE pressure and THP range; zero pressure stays hover.
            if (!setProperty("DigitizerTipThreshold",(unsigned long long)0,32)) return false;
            OSDictionary *penProperties=OSDictionary::withCapacity(1);
            OSNumber *threshold=OSNumber::withNumber((unsigned long long)0,32);
            if (!penProperties || !threshold) {
                OSSafeReleaseNULL(penProperties); OSSafeReleaseNULL(threshold); return false;
            }
            penProperties->setObject("DigitizerTipThreshold",threshold);
            bool published=setProperty("HIDEventServiceProperties",penProperties);
            threshold->release(); penProperties->release();
            if (!published) return false;
            publishContainerID();
            if (!IOHIDDevice::start(provider)) return false;
            // Like the board's other offline HID sink, this device is owned for the boot.
            retain();
            __atomic_store_n(&penDevice,this,__ATOMIC_RELEASE);
#if defined(NATIVE_HID_SOURCE_API) && NATIVE_HID_SOURCE_API
            penBle::start();
            penActionTimer=IOTimerEventSource::timerEventSource(this,penActionTick);
            if(penActionTimer && inputLoop->addEventSource(penActionTimer)==kIOReturnSuccess)
                penActionTimer->setTimeoutMS(250);
            else OSSafeReleaseNULL(penActionTimer);
#endif
            return true;
        }
#endif
        unsigned touch=0;
        touchEnabled=PE_parse_boot_argn("touch-hid",&touch,sizeof(touch)) && touch==1;
        // DigitizerCollectionDispatch: IOHIDEventDriver (setDigitizerProperties) reads it up the service plane and then sends each
        // report's fingers as one digitizer collection with a child per finger. Without it a touch screen gets one event per finger,
        // and backboardd takes each as the whole touch set, so no two fingers are ever down together for UIKit (no pinch, no
        // multi-finger or system gestures).
        if(touchOnly||touchEnabled){setProperty("Built-In",true);setProperty("DisplayIntegrated",true);setProperty("DigitizerCollectionDispatch",true);}
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
        // macOS: WindowServer ties a digitizer to the display whose container ID equals the digitizer's kUSBContainerID (a UUID string,
        // read up the service plane as from a USB device); the built-in display publishes that ID in its EDID (NativeLegacyDisplay.cpp).
        if(touchOnly||touchEnabled)publishContainerID();
#endif
        if(!IOHIDDevice::start(provider))return false;
        timer=IOTimerEventSource::timerEventSource(this,tick);
        if(!timer || inputLoop->addEventSource(timer)!=kIOReturnSuccess) {
            OSSafeReleaseNULL(timer);IOHIDDevice::stop(provider);return false;
        }
        if(touchOnly||touchEnabled) {
            if(&native_touch_set_sink)native_touch_set_sink(&NativeHidInput::touchNotify,this);
        }
        if(!touchOnly && &native_buttons_set_sink)native_buttons_set_sink(&NativeHidInput::buttonsNotify,this);
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
        if(!touchOnly && !penOnly && !penPointerOnly)
            __atomic_store_n(&keyboardDevice,this,__ATOMIC_RELEASE);
#endif
        setProperty("OfflineInputProbe",true);
        native_hid_input_observed(2,0);
        timer->setTimeoutMS(1000);return true;
    }
    void stop(IOService *provider) override {
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
        if(!touchOnly && !penOnly && !penPointerOnly)
            __atomic_store_n(&keyboardDevice,(NativeHidInput *)nullptr,__ATOMIC_RELEASE);
        if (penOnly) {
            if(penActionTimer){penActionTimer->cancelTimeout();inputLoop->removeEventSource(penActionTimer);OSSafeReleaseNULL(penActionTimer);}
#if defined(NATIVE_HID_SOURCE_API) && NATIVE_HID_SOURCE_API
            penBle::stop();
#endif
            __atomic_store_n(&penDevice,(NativeHidInput *)nullptr,__ATOMIC_RELEASE);
        }
        if (penPointerOnly) {
            inputLoop->runAction(&NativeHidInput::penButtonAction,this,nullptr);
            __atomic_store_n(&penPointerDevice,(NativeHidInput *)nullptr,__ATOMIC_RELEASE);
        }
#endif
        if((touchOnly||touchEnabled) && &native_touch_set_sink)native_touch_set_sink(nullptr,nullptr);
        if(!touchOnly && &native_buttons_set_sink)native_buttons_set_sink(nullptr,nullptr);
        if(timer){timer->cancelTimeout();inputLoop->removeEventSource(timer);OSSafeReleaseNULL(timer);}
        IOHIDDevice::stop(provider);
    }
    void free() override {OSSafeReleaseNULL(inputLoop);IOHIDDevice::free();}
};
OSDefineMetaClassAndStructors(NativeHidInput,IOHIDDevice)
extern "C" IOService *native_hid_input_allocate(void) {return new NativeHidInput;}
extern "C" IOService *native_hid_touch_allocate(void) {NativeHidInput *device=new NativeHidInput;if(device)device->setTouchOnly();return device;}
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
extern "C" IOService *native_hid_pen_allocate(void) {
    auto *device = new NativeHidInput;
    if (device) device->setPenOnly();
    return device;
}
extern "C" IOService *native_hid_pen_pointer_allocate(void) {
    auto *device=new NativeHidInput;
    if(device)device->setPenPointerOnly();
    return device;
}
extern "C" bool native_hid_pen_report(int x,int y,unsigned pressure,unsigned flags,int tx,int ty) {
    auto *device = __atomic_load_n(&penDevice,__ATOMIC_ACQUIRE);
    return device && device->sendPen(x,y,pressure,flags,tx,ty);
}
extern "C" bool native_hid_pen_ble_sample(uint32_t *pressure, uint64_t *pressureTime, uint32_t *buttons) {
#if defined(NATIVE_HID_SOURCE_API) && NATIVE_HID_SOURCE_API
    return penBle::sample(pressure, pressureTime, buttons, nullptr, nullptr) > 0;
#else
    if (pressure) *pressure = 0;
    if (pressureTime) *pressureTime = 0;
    if (buttons) *buttons = 0;
    return false;
#endif
}
extern "C" void native_hid_pen_ble_last_id(uint32_t *vid, uint32_t *pid) {
#if defined(NATIVE_HID_SOURCE_API) && NATIVE_HID_SOURCE_API
    uint32_t v = 0, p = 0;
    if (penBle::gLock) {
        IOLockLock(penBle::gLock);
        v = penBle::gLastVid;
        p = penBle::gLastPid;
        IOLockUnlock(penBle::gLock);
    }
    if (vid) *vid = v;
    if (pid) *pid = p;
#else
    if (vid) *vid = 0;
    if (pid) *pid = 0;
#endif
}
extern "C" void native_hid_pen_ble_telemetry(uint64_t out[6]) {
    if (!out) return;
    out[0] = 1;
#if defined(NATIVE_HID_SOURCE_API) && NATIVE_HID_SOURCE_API
    uint32_t pressure = 0, buttons = 0;
    uint64_t ts = 0, reports = 0, lastTs = 0;
    const unsigned attached = penBle::sample(&pressure, &ts, &buttons, &reports, &lastTs);
    const uint64_t now = mach_absolute_time();
    const uint32_t fresh = sheng_pen_ble_fresh_pressure(pressure, ts, now, penBle::gTimeoutTicks);
    uint64_t lastNs = 0;
    if (lastTs) absolutetime_to_nanoseconds(lastTs, &lastNs);
    out[1] = attached;
    out[2] = fresh;
    out[3] = buttons;
    out[4] = reports;
    out[5] = lastNs / 1000000ull;
#else
    out[1] = out[2] = out[3] = out[4] = out[5] = 0;
#endif
}
#endif
