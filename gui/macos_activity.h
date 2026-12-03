// macOS only: an "activity" told to the system for as long as a printer's screen exists.
//
// macOS puts an application that is not in front, or whose windows are covered, down for a nap
// (App Nap): its timers come late, and the programs it started - a printer's run process and
// emulators, which have no window of their own - are held to the same slow timer tiers. A
// printer keeps time in milliseconds whether its window is looked at or not, so while one is
// shown the window says: started by the user, latency critical (NSProcessInfo
// beginActivityWithOptions:reason:). The computer may still go to sleep. The emulators and the
// run process say the same for themselves (qemu/hw/misc/scribbler_darwin.h, timing_macos.rs).
#pragma once
#include <QtGlobal>
#ifdef Q_OS_MACOS
#include <objc/runtime.h>
#include <objc/message.h>

inline void *macActivityBegin(const char *why)
{
    Class info = objc_getClass("NSProcessInfo"), string = objc_getClass("NSString");
    if (!info || !string)
        return nullptr;
    id process = reinterpret_cast<id (*)(Class, SEL)>(objc_msgSend)(info, sel_registerName("processInfo"));
    id reason = reinterpret_cast<id (*)(Class, SEL, const char *)>(objc_msgSend)(string, sel_registerName("stringWithUTF8String:"), why);
    if (!process || !reason)
        return nullptr;
    // NSActivityUserInitiatedAllowingIdleSystemSleep | NSActivityLatencyCritical
    id token = reinterpret_cast<id (*)(id, SEL, unsigned long long, id)>(objc_msgSend)(
        process, sel_registerName("beginActivityWithOptions:reason:"), 0x00EFFFFFULL | 0xFF00000000ULL, reason);
    if (token)
        reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(token, sel_registerName("retain"));
    return token;
}

inline void macActivityEnd(void *token)
{
    if (!token)
        return;
    Class info = objc_getClass("NSProcessInfo");
    id process = reinterpret_cast<id (*)(Class, SEL)>(objc_msgSend)(info, sel_registerName("processInfo"));
    reinterpret_cast<void (*)(id, SEL, id)>(objc_msgSend)(process, sel_registerName("endActivity:"), static_cast<id>(token));
    reinterpret_cast<void (*)(id, SEL)>(objc_msgSend)(static_cast<id>(token), sel_registerName("release"));
}
#endif
