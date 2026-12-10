/*
 * C23-first, C18-compatible.
 *
 * Rules (docs/DESIGN.md 3.1):
 *   - Code is written against C23, but every C23-only construct must come
 *     through a macro defined here. Nothing else in the tree may test
 *     __STDC_VERSION__ and nothing else may use a bare [[attribute]].
 *   - The C18 branch uses compiler builtins (__attribute__, _Static_assert,
 *     __typeof__). Both supported compilers, GCC and Clang, provide them, and
 *     -Wpedantic stays quiet about them because they start with "__".
 *
 * This header is force-included from meson (see -include in src/meson.build),
 * so a translation unit that forgets to include it still compiles.
 */
#ifndef HELMSMAN_COMPAT_H
#define HELMSMAN_COMPAT_H

#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 202311L
#  define HS_HAVE_C23 1
#else
#  define HS_HAVE_C23 0
#endif

/* ---- attributes ------------------------------------------------------- */

#if HS_HAVE_C23
#  define HS_NODISCARD    [[nodiscard]]
#  define HS_MAYBE_UNUSED [[maybe_unused]]
#  define HS_FALLTHROUGH  [[fallthrough]]
#  define HS_NORETURN     [[noreturn]]
#else
#  define HS_NODISCARD    __attribute__((warn_unused_result))
#  define HS_MAYBE_UNUSED __attribute__((unused))
#  define HS_FALLTHROUGH  __attribute__((fallthrough))
#  define HS_NORETURN     _Noreturn
#endif

/* printf format checking: positional, so it also works on C18 declarations. */
#define HS_PRINTF(fmt_idx, arg_idx) \
  __attribute__((format(printf, fmt_idx, arg_idx)))

#define HS_COLD __attribute__((cold))

#define HS_UNUSED_PARAM(x) ((void)(x))

/* ---- declarations ----------------------------------------------------- */

#if HS_HAVE_C23
#  define hs_static_assert static_assert
#  define hs_alignas(n)    alignas(n)
#  define hs_alignof(t)    alignof(t)
#  define hs_typeof        typeof
#else
#  define hs_static_assert _Static_assert
#  define hs_alignas(n)    _Alignas(n)
#  define hs_alignof(t)    _Alignof(t)
#  define hs_typeof        __typeof__
#endif

/* Both compilers share the builtins, so these never need a language branch. */
#define hs_unreachable() __builtin_unreachable()
#define hs_likely(x)     __builtin_expect(!!(x), 1)
#define hs_unlikely(x)   __builtin_expect(!!(x), 0)

#define hs_nullptr NULL

/* ---- small utilities every file uses ---------------------------------- */

#define HS_ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

#define HS_MIN(a, b) ((a) < (b) ? (a) : (b))
#define HS_MAX(a, b) ((a) > (b) ? (a) : (b))

/* Round up to the next multiple of m, which must be a power of two. */
#define HS_ALIGN_UP(v, m) (((v) + ((m) - 1u)) & ~((m) - 1u))

#define HS_CONTAINER_OF(ptr, type, member) \
  ((type *)((char *)(ptr) - offsetof(type, member)))

#define HS_STRINGIFY_(x) #x
#define HS_STRINGIFY(x)  HS_STRINGIFY_(x)

/* ---- compile-time sanity ---------------------------------------------- */

hs_static_assert(sizeof(uint64_t) == 8, "uint64_t must be 64 bits");
hs_static_assert(sizeof(uint32_t) == 4, "uint32_t must be 32 bits");
hs_static_assert(CHAR_BIT == 8, "8-bit bytes are assumed throughout");

#endif /* HELMSMAN_COMPAT_H */
