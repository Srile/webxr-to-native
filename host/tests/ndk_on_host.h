// activity_entry_test: the NDK's android/ headers compiled for this machine instead of for Android. bionic's
// availability macros mean nothing here, and off64_t is its name for a 64-bit off_t. Force-included (CMakeLists.txt).
#pragma once
#define __INTRODUCED_IN(...)
#define __DEPRECATED_IN(...)
#define __REMOVED_IN(...)
#ifdef __APPLE__
#include <sys/types.h>
typedef off_t off64_t;
#endif
