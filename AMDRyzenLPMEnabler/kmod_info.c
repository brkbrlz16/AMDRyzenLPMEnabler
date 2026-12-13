// Kext module info (what Xcode normally generates as <Product>_info.c).
// Version and identifier come from the Makefile.

#include <mach/mach_types.h>

#ifndef __APPLE_CC__
#define __APPLE_CC__ 6000
#endif

extern kern_return_t _start(kmod_info_t *ki, void *data);
extern kern_return_t _stop(kmod_info_t *ki, void *data);

__attribute__((visibility("default")))
KMOD_EXPLICIT_DECL(com.brkbrlz16.AMDRyzenLPMEnabler, MODULE_VERSION, _start, _stop)

__private_extern__ kmod_start_func_t *_realmain = 0;
__private_extern__ kmod_stop_func_t *_antimain = 0;
__private_extern__ int _kext_apple_cc = __APPLE_CC__;

// Some clang versions register C++ static destructors (the OSMetaClass
// object) through __cxa_atexit, which the kernel does not export. This kext
// is injected by OpenCore and never unloaded, so those destructors never need
// to run: accept the registration and drop it.
__attribute__((visibility("hidden")))
int __cxa_atexit(void (*func)(void *), void *arg, void *dso) {
    (void)func; (void)arg; (void)dso;
    return 0;
}
