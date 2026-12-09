// Savage Wind: force-included (-include) into the FidelityFX SDK's C++ sources, so that they build with clang/gcc
// (MinGW-w64 and Linux) unchanged: what MSVC's headers bring in on their own, and its _s functions where the C library
// has none.
//
// From TotK Recomp (https://github.com/valentderah/totk-pc-recomp @ a08476d1, MIT, Copyright (c) 2026 Valiantsin
// Dzerakh), runtime/third_party/FidelityFX/ffx_compat.h, itself from Savage Wind
// (https://github.com/Revivedx/SavageWindRecomp @ bf6146c1, MIT), third_party/FidelityFX/ffx_compat.h. Changes of
// this repository are marked "ps3recomp".
#pragma once

// ps3recomp: the engine loads the Vulkan driver at run time (vulkan-1.dll, libvulkan.so.1, a console's driver) and
// links no loader, so the instance-level calls the SDK's Vulkan backend makes directly (and its one direct
// vkCreateBuffer) go to functions of rsx_vulkan_fsr3.cpp that forward them through the engine's own function
// pointers. Renamed here, before <vulkan/vulkan.h> declares them, so its prototypes declare the forwarders.
#define vkEnumerateDeviceExtensionProperties rsx_ffx_vkEnumerateDeviceExtensionProperties
#define vkGetPhysicalDeviceFeatures rsx_ffx_vkGetPhysicalDeviceFeatures
#define vkGetPhysicalDeviceFeatures2 rsx_ffx_vkGetPhysicalDeviceFeatures2
#define vkGetPhysicalDeviceMemoryProperties rsx_ffx_vkGetPhysicalDeviceMemoryProperties
#define vkGetPhysicalDeviceProperties rsx_ffx_vkGetPhysicalDeviceProperties
#define vkGetPhysicalDeviceProperties2 rsx_ffx_vkGetPhysicalDeviceProperties2
#define vkCreateBuffer rsx_ffx_vkCreateBuffer
#define vkGetDeviceProcAddr rsx_ffx_vkGetDeviceProcAddr

#ifdef __cplusplus
#include <bit>  // ps3recomp: std::popcount in ffx_util.h, which includes nothing for it (MSVC's headers do not bring it)
#include <cmath>
#include <codecvt>  // (std::wstring_convert, which ffx_vk.cpp uses for the debug names: MSVC's headers bring it)
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <locale>
#include <mutex>  // std::lock_guard in ffx_vk.cpp: ffx_types.h includes only <shared_mutex>, and libc++'s does not bring it
#include <new>
#include <string>

// ps3recomp: the forwarders' declarations, also where VK_NO_PROTOTYPES leaves the header's out.
#include <vulkan/vulkan.h>
extern "C" {
VKAPI_ATTR VkResult VKAPI_CALL rsx_ffx_vkEnumerateDeviceExtensionProperties(VkPhysicalDevice, const char*, uint32_t*,
                                                                            VkExtensionProperties*);
VKAPI_ATTR void VKAPI_CALL rsx_ffx_vkGetPhysicalDeviceFeatures(VkPhysicalDevice, VkPhysicalDeviceFeatures*);
VKAPI_ATTR void VKAPI_CALL rsx_ffx_vkGetPhysicalDeviceFeatures2(VkPhysicalDevice, VkPhysicalDeviceFeatures2*);
VKAPI_ATTR void VKAPI_CALL rsx_ffx_vkGetPhysicalDeviceMemoryProperties(VkPhysicalDevice, VkPhysicalDeviceMemoryProperties*);
VKAPI_ATTR void VKAPI_CALL rsx_ffx_vkGetPhysicalDeviceProperties(VkPhysicalDevice, VkPhysicalDeviceProperties*);
VKAPI_ATTR void VKAPI_CALL rsx_ffx_vkGetPhysicalDeviceProperties2(VkPhysicalDevice, VkPhysicalDeviceProperties2*);
VKAPI_ATTR VkResult VKAPI_CALL rsx_ffx_vkCreateBuffer(VkDevice, const VkBufferCreateInfo*, const VkAllocationCallbacks*,
                                                      VkBuffer*);
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL rsx_ffx_vkGetDeviceProcAddr(VkDevice, const char*);
}
#endif

#if !defined(_MSC_VER)
#define swprintf_s swprintf  // (the SDK passes the size)
#if defined(__cplusplus) && !defined(_countof)
template <typename T, size_t N> constexpr size_t ffx_countof_(T (&)[N]) { return N; }
#define _countof(a) ffx_countof_(a)  // (stdlib.h's on Windows; glibc has none)
#endif
#if !defined(_WIN32)
#include <stddef.h>
#include <wchar.h>
static inline int wcscpy_s(wchar_t *d, size_t n, const wchar_t *s) {
    size_t l = wcslen(s);
    if (l >= n) l = n - 1;
    wmemcpy(d, s, l);
    d[l] = 0;
    return 0;
}
static inline int wcscat_s(wchar_t *d, size_t n, const wchar_t *s) {
    size_t l = wcslen(d);
    return l < n ? wcscpy_s(d + l, n - l, s) : 0;
}
static inline int strcpy_s(char *d, size_t n, const char *s) {
    size_t l = strlen(s);
    if (l >= n) l = n - 1;
    memcpy(d, s, l);
    d[l] = 0;
    return 0;
}
// ps3recomp: ffx_vk.cpp turns the resources' wide debug names into narrow ones with it; ASCII is all they hold, so
// no locale is involved (a console's C library may have none)
static inline int wcstombs_s(size_t *ret, char *d, size_t n, const wchar_t *s, size_t count) {
    size_t i = 0;
    if (d && n) {
        for (; s && s[i] && i + 1 < n && i < count; i++) d[i] = (s[i] > 0 && s[i] < 128) ? (char)s[i] : '?';
        d[i] = 0;
    }
    if (ret) *ret = i + 1;
    return 0;
}
#ifdef __cplusplus
template <size_t N> static inline int wcscpy_s(wchar_t (&d)[N], const wchar_t *s) { return wcscpy_s(d, N, s); }
template <size_t N> static inline int strcpy_s(char (&d)[N], const char *s) { return strcpy_s(d, N, s); }
template <size_t N, typename... A> static inline int sprintf_s(char (&d)[N], const char *f, A... a) { return snprintf(d, N, f, a...); }
template <typename... A> static inline int sprintf_s(char *d, size_t n, const char *f, A... a) { return snprintf(d, n, f, a...); }
#endif
#ifndef FFX_UNUSED
#define FFX_UNUSED(x) ((void)(x))  // (ffx_message.cpp: defined by the SDK's Windows headers only)
#endif
#define sprintf_s snprintf  // (the SDK passes the size and uses what it returns: the length written)
#ifndef _countof
#define _countof(a) (sizeof(a) / sizeof((a)[0]))  // (MSVC's and MinGW's stdlib.h have it)
#endif
#endif
#endif

// The contexts are opaque arrays of FFX_SDK_DEFAULT_CONTEXT_SIZE words, sized for Windows, where wchar_t is 2 bytes:
// with Linux's 4-byte wchar_t the frame interpolation context's own part is 768,072 bytes (401,992 with 2-byte
// wchar_t), past its 524,288 (a static assertion in ffx_frameinterpolation.cpp). Twice the room where wchar_t is wider.
// (ps3recomp: sdk/include/FidelityFX/host/ffx_types.h, as Savage Wind patched it, sizes them the same way by itself,
// so rsx_vulkan_fsr3.cpp, which includes it without this header, sees contexts of the same size.)
#include <FidelityFX/host/ffx_types.h>
#if __SIZEOF_WCHAR_T__ > 2
#undef FFX_SDK_DEFAULT_CONTEXT_SIZE
#define FFX_SDK_DEFAULT_CONTEXT_SIZE (1024 * 256)
#endif
#define FFX_UNUSED(x) ((void)(x))  // (as ffx_util.h has it: ffx_message.cpp uses it through ffx_assert.h alone)
