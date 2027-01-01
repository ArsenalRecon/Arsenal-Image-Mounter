/* Compile-time checks for every translation unit in the AIM driver build.
 * Let cl /kernel supply _KERNEL_MODE. This file must not define it. */
#ifndef _KERNEL_MODE
#error VhdAccess requires /kernel.
#endif
#if !defined(_MSC_VER) || _MSC_VER < 1930 || _MSC_VER >= 1950 || defined(__cplusplus)
#error VhdAccess requires the v143 C compiler.
#endif
#if !defined(_WIN64) || (defined(_M_X64) != defined(_AMD64_)) || \
    (defined(_M_ARM64) != defined(_ARM64_)) || (defined(_AMD64_) == defined(_ARM64_))
#error VhdAccess requires matching x64 or ARM64 compiler and WDK targets.
#endif
#ifndef POOL_ZERO_DOWN_LEVEL_SUPPORT
#error VhdAccess requires downlevel pool support.
#endif
#ifndef WIN9X_COMPAT_SPINLOCK
#error VhdAccess requires the downlevel spinlock definitions.
#endif
