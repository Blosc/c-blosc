/*********************************************************************
  Blosc - Blocked Shuffling and Compression Library

  Copyright (c) 2021  Blosc Development Team <blosc@blosc.org>
  https://blosc.org
  License: BSD 3-Clause (see LICENSE.txt)

  See LICENSE.txt for details about copyright and rights to use.
**********************************************************************/

/*********************************************************************
  The code in this file is heavily based on FastLZ, a lightning-fast
  lossless compression library.  See LICENSES/FASTLZ.txt for details.
**********************************************************************/


#include "blosclz.h"
#include "fastcopy.h"
#include "shuffle.h"

#include <stdbool.h>
#include <stddef.h>

#if defined(_MSC_VER)
#include <intrin.h>
#endif

#if defined(__AVX2__)
#include <immintrin.h>
#elif defined(__SSSE3__)
#include <tmmintrin.h>
#elif defined(__SSE2__) || defined(__x86_64__) || defined(_M_X64)
#include <emmintrin.h>
#endif

#if defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#endif

#define BLOSCLZ_LIKELY(c)    (c)
#define BLOSCLZ_UNLIKELY(c)  (c)

/*
 * Use inlined functions for supported systems.
 */
#if defined(_MSC_VER) && !defined(__cplusplus)   /* Visual Studio */
#define inline __inline  /* Visual C is not C99, but supports some kind of inline */
#endif

#define MAX_COPY 32U
#define MAX_DISTANCE 8191
#define MAX_FARDISTANCE (65535 + MAX_DISTANCE - 1)

#define HASH_LOG (14U)

#if (defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__) || \
    defined(__BIG_ENDIAN__) || defined(__AARCH64EB__)
#define BLOSCLZ_BIG_ENDIAN 1
#define BLOSCLZ_PREFIX6_MASK 0xFFFFFFFFFFFF0000ULL
#else
#define BLOSCLZ_BIG_ENDIAN 0
#define BLOSCLZ_PREFIX6_MASK 0x0000FFFFFFFFFFFFULL
#endif

#if defined(_MSC_VER)
#define BLOSCLZ_ALWAYS_INLINE static __forceinline
#define BLOSCLZ_NOINLINE static __declspec(noinline)
#else
#define BLOSCLZ_ALWAYS_INLINE static inline __attribute__((always_inline))
#define BLOSCLZ_NOINLINE static __attribute__((noinline))
#endif

BLOSCLZ_ALWAYS_INLINE uint64_t blosclz_readu64(const uint8_t *p) {
  uint64_t v;
  memcpy(&v, p, sizeof(v));
  return v;
}

BLOSCLZ_ALWAYS_INLINE uint32_t blosclz_hash6_u64(uint64_t seq, uint8_t hashlog) {
  uint64_t s = seq & BLOSCLZ_PREFIX6_MASK;
  return (uint32_t)((s * 11400714819323198485ULL) >> (64U - hashlog));
}

/* Hash 6 bytes to match minlen == 4 (6-byte minimum match). On low-cardinality
 * shuffled streams (e.g. 2-symbol byte planes), a 6-byte hash avoids collapsing
 * the table to 16 buckets and eliminates short-match rejection thrashing. */
BLOSCLZ_ALWAYS_INLINE uint32_t blosclz_hash6(const uint8_t *p, uint8_t hashlog) {
  return blosclz_hash6_u64(blosclz_readu64(p), hashlog);
}

#if defined(__GNUC__) || defined(__clang__)
/* 32-bit ctz is only used by x86 movemask paths; guard to avoid unused warnings on ARM64 */
#if defined(__SSE2__) || defined(__AVX2__)
static inline unsigned blosclz_ctz32(uint32_t v) {
  return (unsigned)__builtin_ctz(v);
}
#define BLOSCLZ_HAVE_CTZ32 1
#endif
static inline unsigned blosclz_ctz64(uint64_t v) {
  return (unsigned)__builtin_ctzll(v);
}
#define BLOSCLZ_HAVE_CTZ64 1
#elif defined(_MSC_VER)
/* 32-bit ctz is only used by x86 movemask paths; guard to avoid unused warnings on ARM64 */
#if defined(__SSE2__) || defined(__AVX2__)
static inline unsigned blosclz_ctz32(uint32_t v) {
  unsigned long idx;
  _BitScanForward(&idx, v);
  return (unsigned)idx;
}
#define BLOSCLZ_HAVE_CTZ32 1
#endif
#if defined(_M_X64) || defined(_M_ARM64)
static inline unsigned blosclz_ctz64(uint64_t v) {
  unsigned long idx;
  _BitScanForward64(&idx, v);
  return (unsigned)idx;
}
#define BLOSCLZ_HAVE_CTZ64 1
#endif
#endif

#if defined(BLOSCLZ_AVX2_ENABLED) && !defined(__AVX2__)
int blosclz_compress_avx2(int clevel, const void* input, int length,
                          void* output, int maxout, blosclz_state* state);
int blosclz_decompress_avx2(const void* input, int length, void* output, int maxout);
#endif

#if defined(__AVX2__)
/* Keep the short word comparison inline and share the longer AVX2 scan. */
BLOSCLZ_NOINLINE uint8_t *get_run_long(uint8_t *ip, const uint8_t *ip_bound, const uint8_t *ref, uint8_t x) {
  /* Broadcast the run byte across all 32 lanes once outside the loop */
  const __m256i value = _mm256_set1_epi8((char)x);
  /* Scan long runs in 128-byte (4x32B) groups with a single reduction */
  while (ip_bound - ip >= 128) {
    __m256i cmp0 = _mm256_cmpeq_epi8(value, _mm256_loadu_si256((const __m256i *)ref));
    __m256i cmp1 = _mm256_cmpeq_epi8(value, _mm256_loadu_si256((const __m256i *)(ref + 32)));
    __m256i cmp2 = _mm256_cmpeq_epi8(value, _mm256_loadu_si256((const __m256i *)(ref + 64)));
    __m256i cmp3 = _mm256_cmpeq_epi8(value, _mm256_loadu_si256((const __m256i *)(ref + 96)));
    __m256i eq01 = _mm256_and_si256(cmp0, cmp1);
    __m256i eq23 = _mm256_and_si256(cmp2, cmp3);
    if ((uint32_t)_mm256_movemask_epi8(_mm256_and_si256(eq01, eq23)) != 0xFFFFFFFFU) {
      /* Pinpoint the first differing byte directly from the compare vectors */
      if ((uint32_t)_mm256_movemask_epi8(eq01) != 0xFFFFFFFFU) {
        uint32_t m0 = (uint32_t)_mm256_movemask_epi8(cmp0);
        if (m0 != 0xFFFFFFFFU) {
#if defined(BLOSCLZ_HAVE_CTZ32)
          return ip + blosclz_ctz32(~m0);
#else
          while (*ref++ == x) ip++;
          return ip;
#endif
        }
        uint32_t m1 = (uint32_t)_mm256_movemask_epi8(cmp1);
#if defined(BLOSCLZ_HAVE_CTZ32)
        return ip + 32 + blosclz_ctz32(~m1);
#else
        ip += 32;
        ref += 32;
        while (*ref++ == x) ip++;
        return ip;
#endif
      }
      uint32_t m2 = (uint32_t)_mm256_movemask_epi8(cmp2);
      if (m2 != 0xFFFFFFFFU) {
#if defined(BLOSCLZ_HAVE_CTZ32)
        return ip + 64 + blosclz_ctz32(~m2);
#else
        ip += 64;
        ref += 64;
        while (*ref++ == x) ip++;
        return ip;
#endif
      }
      uint32_t m3 = (uint32_t)_mm256_movemask_epi8(cmp3);
#if defined(BLOSCLZ_HAVE_CTZ32)
      return ip + 96 + blosclz_ctz32(~m3);
#else
      ip += 96;
      ref += 96;
      while (*ref++ == x) ip++;
      return ip;
#endif
    }
    ip += 128;
    ref += 128;
  }
  /* Narrow 32-byte and 16-byte vector tails */
  while (ip_bound - ip >= 32) {
    __m256i cmp = _mm256_cmpeq_epi8(value, _mm256_loadu_si256((const __m256i *)ref));
    uint32_t mask = (uint32_t)_mm256_movemask_epi8(cmp);
    if (mask != 0xFFFFFFFFU) {
#if defined(BLOSCLZ_HAVE_CTZ32)
      return ip + blosclz_ctz32(~mask);
#else
      while (*ref++ == x) ip++;
      return ip;
#endif
    }
    ip += 32;
    ref += 32;
  }
  if (ip_bound - ip >= 16) {
    __m128i cmp = _mm_cmpeq_epi8(_mm256_castsi256_si128(value),
                                 _mm_loadu_si128((const __m128i *)ref));
    uint32_t mask = (uint32_t)_mm_movemask_epi8(cmp);
    if (mask != 0xFFFFU) {
#if defined(BLOSCLZ_HAVE_CTZ32)
      return ip + blosclz_ctz32(~mask);
#else
      while (*ref++ == x) ip++;
      return ip;
#endif
    }
    ip += 16;
    ref += 16;
  }
  /* Keep the original run byte: ref trails ip by one byte, so ip[-1] has
   * not necessarily been checked when a vector iteration ends. */
  while ((ip < ip_bound) && (*ref++ == x)) ip++;
  return ip;
}

BLOSCLZ_ALWAYS_INLINE uint8_t *get_run_32(uint8_t *ip, const uint8_t *ip_bound, const uint8_t *ref) {
  uint8_t x = ip[-1];
  /* Most runs in shuffled floating-point streams are short; check 8 bytes in a
   * GPR before broadcasting into YMM registers and loading 128 bytes. */
  if (ip_bound - ip >= 8) {
    uint64_t val = (uint64_t)x * 0x0101010101010101ULL;
    uint64_t r = blosclz_readu64(ref);
    uint64_t diff = val ^ r;
    if (diff) {
#if defined(BLOSCLZ_HAVE_CTZ64)
      return ip + (blosclz_ctz64(diff) >> 3);
#else
      while (*ref++ == x) ip++;
      return ip;
#endif
    }
    ip += 8;
    ref += 8;
  }
  return get_run_long(ip, ip_bound, ref, x);
}

BLOSCLZ_NOINLINE uint8_t *get_match_long(uint8_t *ip, const uint8_t *ip_bound, const uint8_t *ref) {
  /* Scan long matches in 128-byte (4x32B) groups with a single reduction */
  while (ip_bound - ip >= 128) {
    __m256i cmp0 = _mm256_cmpeq_epi8(_mm256_loadu_si256((const __m256i *)ip),
                                     _mm256_loadu_si256((const __m256i *)ref));
    __m256i cmp1 = _mm256_cmpeq_epi8(_mm256_loadu_si256((const __m256i *)(ip + 32)),
                                     _mm256_loadu_si256((const __m256i *)(ref + 32)));
    __m256i cmp2 = _mm256_cmpeq_epi8(_mm256_loadu_si256((const __m256i *)(ip + 64)),
                                     _mm256_loadu_si256((const __m256i *)(ref + 64)));
    __m256i cmp3 = _mm256_cmpeq_epi8(_mm256_loadu_si256((const __m256i *)(ip + 96)),
                                     _mm256_loadu_si256((const __m256i *)(ref + 96)));
    __m256i eq01 = _mm256_and_si256(cmp0, cmp1);
    __m256i eq23 = _mm256_and_si256(cmp2, cmp3);
    if ((uint32_t)_mm256_movemask_epi8(_mm256_and_si256(eq01, eq23)) != 0xFFFFFFFFU) {
      /* Pinpoint the first mismatch (+1 matches the scalar post-increment contract) */
      if ((uint32_t)_mm256_movemask_epi8(eq01) != 0xFFFFFFFFU) {
        uint32_t m0 = (uint32_t)_mm256_movemask_epi8(cmp0);
        if (m0 != 0xFFFFFFFFU) {
#if defined(BLOSCLZ_HAVE_CTZ32)
          return ip + blosclz_ctz32(~m0) + 1;
#else
          while (*ref++ == *ip++) {}
          return ip;
#endif
        }
        uint32_t m1 = (uint32_t)_mm256_movemask_epi8(cmp1);
#if defined(BLOSCLZ_HAVE_CTZ32)
        return ip + 32 + blosclz_ctz32(~m1) + 1;
#else
        ip += 32;
        ref += 32;
        while (*ref++ == *ip++) {}
        return ip;
#endif
      }
      uint32_t m2 = (uint32_t)_mm256_movemask_epi8(cmp2);
      if (m2 != 0xFFFFFFFFU) {
#if defined(BLOSCLZ_HAVE_CTZ32)
        return ip + 64 + blosclz_ctz32(~m2) + 1;
#else
        ip += 64;
        ref += 64;
        while (*ref++ == *ip++) {}
        return ip;
#endif
      }
      uint32_t m3 = (uint32_t)_mm256_movemask_epi8(cmp3);
#if defined(BLOSCLZ_HAVE_CTZ32)
      return ip + 96 + blosclz_ctz32(~m3) + 1;
#else
      ip += 96;
      ref += 96;
      while (*ref++ == *ip++) {}
      return ip;
#endif
    }
    ip += 128;
    ref += 128;
  }
  /* Narrow 32-byte, 16-byte, and scalar tails */
  while (ip_bound - ip >= 32) {
    __m256i cmp = _mm256_cmpeq_epi8(_mm256_loadu_si256((const __m256i *)ip),
                                    _mm256_loadu_si256((const __m256i *)ref));
    uint32_t mask = (uint32_t)_mm256_movemask_epi8(cmp);
    if (mask != 0xFFFFFFFFU) {
#if defined(BLOSCLZ_HAVE_CTZ32)
      return ip + blosclz_ctz32(~mask) + 1;
#else
      while (*ref++ == *ip++) {}
      return ip;
#endif
    }
    ip += 32;
    ref += 32;
  }
  if (ip_bound - ip >= 16) {
    __m128i cmp = _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i *)ip),
                                 _mm_loadu_si128((const __m128i *)ref));
    uint32_t mask = (uint32_t)_mm_movemask_epi8(cmp);
    if (mask != 0xFFFFU) {
#if defined(BLOSCLZ_HAVE_CTZ32)
      return ip + blosclz_ctz32(~mask) + 1;
#else
      while (*ref++ == *ip++) {}
      return ip;
#endif
    }
    ip += 16;
    ref += 16;
  }
  while ((ip < ip_bound) && (*ref++ == *ip++)) {}
  return ip;
}

BLOSCLZ_ALWAYS_INLINE uint8_t *get_match_32(uint8_t *ip, const uint8_t *ip_bound, const uint8_t *ref) {
  /* Most matches in floating-point byte deltas are short. Avoid wide vector
   * comparisons for these; a little-endian 64-bit scan locates a mismatch
   * without a byte-at-a-time loop. */
  if (ip_bound - ip >= 8) {
    uint64_t a, b;
    memcpy(&a, ip, sizeof(a));
    memcpy(&b, ref, sizeof(b));
    uint64_t diff = a ^ b;
    if (diff) {
#if defined(BLOSCLZ_HAVE_CTZ64)
      return ip + (blosclz_ctz64(diff) >> 3) + 1;
#else
      while (*ref++ == *ip++) {}
      return ip;
#endif
    }
    ip += 8;
    ref += 8;
  }
  return get_match_long(ip, ip_bound, ref);
}
#endif

#if defined(__SSE2__) && !defined(__AVX2__)
BLOSCLZ_ALWAYS_INLINE uint8_t *get_run_16(uint8_t *ip, const uint8_t *ip_bound, const uint8_t *ref) {
  uint8_t x = ip[-1];
  /* Fast 8-byte GPR check for short runs before setting up 16-byte vectors */
  if (ip_bound - ip >= 8) {
    uint64_t val = (uint64_t)x * 0x0101010101010101ULL;
    uint64_t r = blosclz_readu64(ref);
    uint64_t diff = val ^ r;
    if (diff) {
#if defined(BLOSCLZ_HAVE_CTZ64)
      return ip + (blosclz_ctz64(diff) >> 3);
#else
      while (*ref++ == x) ip++;
      return ip;
#endif
    }
    ip += 8;
    ref += 8;
  }
  /* Broadcast the run byte across all 16 lanes once outside the loop */
  const __m128i value = _mm_set1_epi8((char)x);
  /* Scan long runs in 64-byte (4x16B) groups with a single reduction */
  while (ip_bound - ip >= 64) {
    __m128i cmp0 = _mm_cmpeq_epi8(value, _mm_loadu_si128((const __m128i *)ref));
    __m128i cmp1 = _mm_cmpeq_epi8(value, _mm_loadu_si128((const __m128i *)(ref + 16)));
    __m128i cmp2 = _mm_cmpeq_epi8(value, _mm_loadu_si128((const __m128i *)(ref + 32)));
    __m128i cmp3 = _mm_cmpeq_epi8(value, _mm_loadu_si128((const __m128i *)(ref + 48)));
    __m128i eq01 = _mm_and_si128(cmp0, cmp1);
    __m128i eq23 = _mm_and_si128(cmp2, cmp3);
    if (_mm_movemask_epi8(_mm_and_si128(eq01, eq23)) != 0xFFFF) {
      /* Pinpoint the first differing byte directly from the compare vectors */
      if (_mm_movemask_epi8(eq01) != 0xFFFF) {
        uint32_t m0 = (uint32_t)_mm_movemask_epi8(cmp0);
        if (m0 != 0xFFFFU) {
#if defined(BLOSCLZ_HAVE_CTZ32)
          return ip + blosclz_ctz32(~m0);
#else
          while (*ref++ == x) ip++;
          return ip;
#endif
        }
        uint32_t m1 = (uint32_t)_mm_movemask_epi8(cmp1);
#if defined(BLOSCLZ_HAVE_CTZ32)
        return ip + 16 + blosclz_ctz32(~m1);
#else
        ip += 16;
        ref += 16;
        while (*ref++ == x) ip++;
        return ip;
#endif
      }
      uint32_t m2 = (uint32_t)_mm_movemask_epi8(cmp2);
      if (m2 != 0xFFFFU) {
#if defined(BLOSCLZ_HAVE_CTZ32)
        return ip + 32 + blosclz_ctz32(~m2);
#else
        ip += 32;
        ref += 32;
        while (*ref++ == x) ip++;
        return ip;
#endif
      }
      uint32_t m3 = (uint32_t)_mm_movemask_epi8(cmp3);
#if defined(BLOSCLZ_HAVE_CTZ32)
      return ip + 48 + blosclz_ctz32(~m3);
#else
      ip += 48;
      ref += 48;
      while (*ref++ == x) ip++;
      return ip;
#endif
    }
    ip += 64;
    ref += 64;
  }
  /* Narrow 16-byte vector tail */
  while (ip_bound - ip >= 16) {
    __m128i cmp = _mm_cmpeq_epi8(value, _mm_loadu_si128((const __m128i *)ref));
    uint32_t mask = (uint32_t)_mm_movemask_epi8(cmp);
    if (mask != 0xFFFFU) {
#if defined(BLOSCLZ_HAVE_CTZ32)
      return ip + blosclz_ctz32(~mask);
#else
      while (*ref++ == x) ip++;
      return ip;
#endif
    }
    ip += 16;
    ref += 16;
  }
  /* Keep the original run byte: ref trails ip by one byte, so ip[-1] has
   * not necessarily been checked when a vector iteration ends. */
  while ((ip < ip_bound) && (*ref++ == x)) ip++;
  return ip;
}
#endif


#if !defined(__aarch64__) && !defined(_M_ARM64) && !defined(__SSE2__) && !defined(__AVX2__)
static uint8_t *get_run(uint8_t *ip, const uint8_t *ip_bound, const uint8_t *ref) {
  uint8_t x = ip[-1];
  uint64_t value;
  memset(&value, x, sizeof(value));
  while (ip_bound - ip >= 8 && blosclz_readu64(ref) == value) {
    ip += 8;
    ref += 8;
  }
  while ((ip < ip_bound) && (*ref++ == x)) ip++;
  return ip;
}

/* Advance past the first differing byte. */
static uint8_t *get_match(uint8_t *ip, const uint8_t *ip_bound, const uint8_t *ref) {
  while (ip_bound - ip >= 8 && blosclz_readu64(ref) == blosclz_readu64(ip)) {
    ip += 8;
    ref += 8;
  }
  while ((ip < ip_bound) && (*ref++ == *ip++)) {}
  return ip;
}
#endif


#if defined(__SSE2__) && !defined(__AVX2__)
BLOSCLZ_ALWAYS_INLINE uint8_t *get_match_16(uint8_t *ip, const uint8_t *ip_bound, const uint8_t *ref) {
  /* Most matches in floating-point byte deltas are short. Avoid wide vector
   * comparisons for these; a little-endian 64-bit scan locates a mismatch
   * without a byte-at-a-time loop. */
  if (ip_bound - ip >= 8) {
    uint64_t a, b;
    memcpy(&a, ip, sizeof(a));
    memcpy(&b, ref, sizeof(b));
    uint64_t diff = a ^ b;
    if (diff) {
#if defined(BLOSCLZ_HAVE_CTZ64)
      return ip + (blosclz_ctz64(diff) >> 3) + 1;
#else
      while (*ref++ == *ip++) {}
      return ip;
#endif
    }
    ip += 8;
    ref += 8;
  }
  /* Scan long matches in 64-byte (4x16B) groups with a single reduction */
  while (ip_bound - ip >= 64) {
    __m128i cmp0 = _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i *)ip),
                                  _mm_loadu_si128((const __m128i *)ref));
    __m128i cmp1 = _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i *)(ip + 16)),
                                  _mm_loadu_si128((const __m128i *)(ref + 16)));
    __m128i cmp2 = _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i *)(ip + 32)),
                                  _mm_loadu_si128((const __m128i *)(ref + 32)));
    __m128i cmp3 = _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i *)(ip + 48)),
                                  _mm_loadu_si128((const __m128i *)(ref + 48)));
    __m128i eq01 = _mm_and_si128(cmp0, cmp1);
    __m128i eq23 = _mm_and_si128(cmp2, cmp3);
    if (_mm_movemask_epi8(_mm_and_si128(eq01, eq23)) != 0xFFFF) {
      /* Pinpoint the first mismatch (+1 matches the scalar post-increment contract) */
      if (_mm_movemask_epi8(eq01) != 0xFFFF) {
        uint32_t m0 = (uint32_t)_mm_movemask_epi8(cmp0);
        if (m0 != 0xFFFFU) {
#if defined(BLOSCLZ_HAVE_CTZ32)
          return ip + blosclz_ctz32(~m0) + 1;
#else
          while (*ref++ == *ip++) {}
          return ip;
#endif
        }
        uint32_t m1 = (uint32_t)_mm_movemask_epi8(cmp1);
#if defined(BLOSCLZ_HAVE_CTZ32)
        return ip + 16 + blosclz_ctz32(~m1) + 1;
#else
        ip += 16;
        ref += 16;
        while (*ref++ == *ip++) {}
        return ip;
#endif
      }
      uint32_t m2 = (uint32_t)_mm_movemask_epi8(cmp2);
      if (m2 != 0xFFFFU) {
#if defined(BLOSCLZ_HAVE_CTZ32)
        return ip + 32 + blosclz_ctz32(~m2) + 1;
#else
        ip += 32;
        ref += 32;
        while (*ref++ == *ip++) {}
        return ip;
#endif
      }
      uint32_t m3 = (uint32_t)_mm_movemask_epi8(cmp3);
#if defined(BLOSCLZ_HAVE_CTZ32)
      return ip + 48 + blosclz_ctz32(~m3) + 1;
#else
      ip += 48;
      ref += 48;
      while (*ref++ == *ip++) {}
      return ip;
#endif
    }
    ip += 64;
    ref += 64;
  }
  while (ip_bound - ip >= 16) {
    __m128i cmp = _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i *)ip),
                                 _mm_loadu_si128((const __m128i *)ref));
    uint32_t mask = (uint32_t)_mm_movemask_epi8(cmp);
    if (mask != 0xFFFFU) {
#if defined(BLOSCLZ_HAVE_CTZ32)
      return ip + blosclz_ctz32(~mask) + 1;
#else
      while (*ref++ == *ip++) {}
      return ip;
#endif
    }
    ip += 16;
    ref += 16;
  }
  /* Look into the remainder */
  while ((ip < ip_bound) && (*ref++ == *ip++)) {}
  return ip;
}
#endif


#if defined(__aarch64__) || defined(_M_ARM64)
/* Reduce 4x32-bit lanes instead of 16x8-bit lanes (umaxv.4s is faster than uminv.16b) */
static inline bool blosclz_neon_any_nonzero(uint8x16_t v) {
  return vmaxvq_u32(vreinterpretq_u32_u8(v)) != 0;
}

/* Check long matches in cache-line-sized groups.  Reduce just once per group,
 * then use the narrow loop to locate the first differing byte. */
static uint8_t *get_match_neon(uint8_t *ip, const uint8_t *bound, const uint8_t *ref) {
  /* Most matches in floating-point byte deltas are short.  Avoid four vector
   * comparisons for these; AArch64's little-endian word scan locates a mismatch
   * without a byte-at-a-time loop. */
  if (bound - ip >= 8) {
    uint64_t a, b;
    memcpy(&a, ip, sizeof(a));
    memcpy(&b, ref, sizeof(b));
    uint64_t diff = a ^ b;
    if (diff) {
#if defined(BLOSCLZ_HAVE_CTZ64) && !BLOSCLZ_BIG_ENDIAN
      return ip + (blosclz_ctz64(diff) >> 3) + 1;
#else
      while (*ref++ == *ip++) {}
      return ip;
#endif
    }
    ip += 8;
    ref += 8;
  }
  while (bound - ip >= 64) {
    /* Accumulate bytewise differences via XOR+OR to test 64 bytes with one 32-bit max reduction */
    uint8x16_t d0 = veorq_u8(vld1q_u8(ip), vld1q_u8(ref));
    uint8x16_t d1 = veorq_u8(vld1q_u8(ip + 16), vld1q_u8(ref + 16));
    uint8x16_t d2 = veorq_u8(vld1q_u8(ip + 32), vld1q_u8(ref + 32));
    uint8x16_t d3 = veorq_u8(vld1q_u8(ip + 48), vld1q_u8(ref + 48));
    uint8x16_t d01 = vorrq_u8(d0, d1);
    uint8x16_t d23 = vorrq_u8(d2, d3);
    if (blosclz_neon_any_nonzero(vorrq_u8(d01, d23))) {
      break;
    }
    ip += 64;
    ref += 64;
  }
  /* The 64-byte group may already contain a mismatch. Locate it a word
   * at a time, using the same post-increment convention as the scalar tail. */
  while (bound - ip >= 8) {
    uint64_t diff = blosclz_readu64(ip) ^ blosclz_readu64(ref);
    if (diff) {
#if defined(BLOSCLZ_HAVE_CTZ64) && !BLOSCLZ_BIG_ENDIAN
      return ip + (blosclz_ctz64(diff) >> 3) + 1;
#else
      break;
#endif
    }
    ip += 8;
    ref += 8;
  }
  while (ip < bound && *ref++ == *ip++) {}
  return ip;
}

static uint8_t *get_run_neon(uint8_t *ip, const uint8_t *bound, const uint8_t *ref) {
  uint8_t x = ip[-1];
  if (bound - ip >= 8) {
    uint64_t val = (uint64_t)x * 0x0101010101010101ULL;
    uint64_t r = blosclz_readu64(ref);
    uint64_t diff = val ^ r;
    if (diff) {
#if defined(BLOSCLZ_HAVE_CTZ64) && !BLOSCLZ_BIG_ENDIAN
      return ip + (blosclz_ctz64(diff) >> 3);
#else
      while (*ref++ == x) ip++;
      return ip;
#endif
    }
    ip += 8;
    ref += 8;
  }
  uint8x16_t value = vdupq_n_u8(x);
  while (bound - ip >= 64) {
    /* Accumulate differences from the run byte via XOR+OR with one 32-bit max reduction */
    uint8x16_t d0 = veorq_u8(value, vld1q_u8(ref));
    uint8x16_t d1 = veorq_u8(value, vld1q_u8(ref + 16));
    uint8x16_t d2 = veorq_u8(value, vld1q_u8(ref + 32));
    uint8x16_t d3 = veorq_u8(value, vld1q_u8(ref + 48));
    uint8x16_t d01 = vorrq_u8(d0, d1);
    uint8x16_t d23 = vorrq_u8(d2, d3);
    if (blosclz_neon_any_nonzero(vorrq_u8(d01, d23))) {
      break;
    }
    ip += 64;
    ref += 64;
  }
  while (bound - ip >= 16) {
    /* Check 16-byte tail chunks via XOR and 4-lane u32 reduction before scalar scan */
    if (blosclz_neon_any_nonzero(veorq_u8(value, vld1q_u8(ref)))) {
      while (*ref++ == x) ip++;
      return ip;
    }
    ip += 16;
    ref += 16;
  }
  /* Keep the original run byte: ref trails ip by one byte, so ip[-1] has
   * not necessarily been checked when a vector iteration ends. */
  while (ip < bound && *ref++ == x) ip++;
  return ip;
}
#endif

BLOSCLZ_ALWAYS_INLINE uint8_t* get_run_fast(uint8_t* ip, const uint8_t* ip_bound, const uint8_t* ref) {
#if defined(__AVX2__)
  return get_run_32(ip, ip_bound, ref);
#elif defined(__SSE2__)
  return get_run_16(ip, ip_bound, ref);
#elif defined(__aarch64__) || defined(_M_ARM64)
  return get_run_neon(ip, ip_bound, ref);
#else
  return get_run(ip, ip_bound, ref);
#endif
}

BLOSCLZ_ALWAYS_INLINE uint8_t* get_match_fast(uint8_t* ip, const uint8_t* ip_bound, const uint8_t* ref) {
#if defined(__AVX2__)
  return get_match_32(ip, ip_bound, ref);
#elif defined(__SSE2__)
  return get_match_16(ip, ip_bound, ref);
#elif defined(__aarch64__) || defined(_M_ARM64)
  return get_match_neon(ip, ip_bound, ref);
#else
  return get_match(ip, ip_bound, ref);
#endif
}

BLOSCLZ_ALWAYS_INLINE uint8_t* emit_literals(uint8_t* op, const uint8_t* op_limit,
                                             const uint8_t* lit_start, size_t lit_len) {
  while (lit_len >= MAX_COPY) {
    if (BLOSCLZ_UNLIKELY((size_t)(op_limit - op) < MAX_COPY + 1)) {
      return NULL;
    }
    *op++ = MAX_COPY - 1;
    memcpy(op, lit_start, MAX_COPY);
    op += MAX_COPY;
    lit_start += MAX_COPY;
    lit_len -= MAX_COPY;
  }
  if (lit_len > 0) {
    if (BLOSCLZ_UNLIKELY((size_t)(op_limit - op) < lit_len + 1)) {
      return NULL;
    }
    *op++ = (uint8_t)(lit_len - 1);
    memcpy(op, lit_start, lit_len);
    op += lit_len;
  }
  return op;
}

#define MATCH_SHORT(op, op_limit, len, distance) {        \
  if (BLOSCLZ_UNLIKELY((op_limit) - (op) < 2))            \
    goto out;                                             \
  *(op)++ = (uint8_t)(((len) << 5U) + ((distance) >> 8U));\
  *(op)++ = (uint8_t)(((distance) & 255U));               \
}

BLOSCLZ_ALWAYS_INLINE uint8_t* emit_long_match(uint8_t* op, const uint8_t* limit,
                                               unsigned len, unsigned distance) {
  bool is_far = distance >= MAX_DISTANCE;
  if (op == limit) return NULL;
  len -= 7;
  *op++ = (uint8_t)((7U << 5U) + (is_far ? 31 : distance >> 8));
  while (len >= 255) {
    if (op == limit) return NULL;
    *op++ = 255;
    len -= 255;
  }
  if (op == limit) return NULL;
  *op++ = (uint8_t)len;
  if (limit - op < (is_far ? 3 : 1)) return NULL;
  if (is_far) {
    distance -= MAX_DISTANCE;
    *op++ = 255;
    *op++ = (uint8_t)(distance >> 8);
  }
  *op++ = (uint8_t)distance;
  return op;
}

#define MATCH_SHORT_FAR(op, op_limit, len, distance) {      \
  if (BLOSCLZ_UNLIKELY((op_limit) - (op) < 4))              \
    goto out;                                               \
  *(op)++ = (uint8_t)(((len) << 5U) + 31);                  \
  *(op)++ = 255;                                            \
  *(op)++ = (uint8_t)((distance) >> 8U);                    \
  *(op)++ = (uint8_t)((distance) & 255U);                   \
}

/* Hash entries are stored as position + base.  Entries below base belong to
 * a previous pass and read as position 0, exactly like a zeroed table.  With
 * no state, base is always 0 and the table is memset as usual.
 * Compute the masked difference branchlessly so compilers (notably GCC 14)
 * do not emit a mispredicting branch on every hash lookup. */
BLOSCLZ_ALWAYS_INLINE uint32_t blosclz_htab_get_tagged(uint32_t entry, uint32_t base) {
  uint32_t valid = 0U - (uint32_t)(entry >= base);
  return (entry - base) & valid;
}
#define HTAB_GET(entry, base) (tagged ? blosclz_htab_get_tagged((entry), (base)) : (entry))

// Get a guess for the compressed size of a buffer window
BLOSCLZ_ALWAYS_INLINE double get_cratio(uint8_t* ibase, int maxlen, int minlen, int ipshift, uint32_t htab[],
                                        uint8_t hashlog, uint32_t base, const int tagged) {
  if (maxlen < 16) {
    return 0.0;
  }
  uint8_t* ip = ibase + 4;
  uint8_t* lit_start = ibase;
  int32_t oc = 0;
  const uint16_t hashlen = (1U << hashlog);
  uint16_t limit = (maxlen > hashlen) ? hashlen : (uint16_t)maxlen;
  uint8_t* ip_end = ibase + limit;
  uint8_t* ip_bound = ip_end - 1;
  uint8_t* ip_limit = ip_end - 12;

  /* main loop */
  while (BLOSCLZ_LIKELY(ip < ip_limit)) {
    uint8_t* anchor = ip;    /* comparison starting-point */

    /* find potential match */
    uint32_t hval = blosclz_hash6(ip, hashlog);
    const uint8_t* ref = ibase + HTAB_GET(htab[hval], base);

    /* calculate distance to the match */
    unsigned distance = (unsigned int)(anchor - ref);

    /* update hash table */
    htab[hval] = (uint32_t)(anchor - ibase) + base;

    if (distance == 0 || distance >= MAX_FARDISTANCE) {
      ip = anchor + 1;
      continue;
    }

    /* Check the full 6-byte prefix (matching minlen == 4) in one 64-bit op */
    uint64_t a64 = blosclz_readu64(anchor);
    uint64_t b64 = blosclz_readu64(ref);
    uint64_t diff = a64 ^ b64;
    if ((diff & BLOSCLZ_PREFIX6_MASK) != 0) {
      ip = anchor + 1;
      continue;
    }

    /* distance is biased */
    distance--;

    /* get runs or matches; zero distance means a run */
    if (BLOSCLZ_UNLIKELY(!distance)) {
      ip = get_run_fast(anchor + 4, ip_bound, ref + 4);
    }
#if !BLOSCLZ_BIG_ENDIAN && defined(BLOSCLZ_HAVE_CTZ64)
    else if (diff != 0) {
      ip = anchor + (blosclz_ctz64(diff) >> 3) + 1;
    }
    else {
      ip = get_match_fast(anchor + 8, ip_bound, ref + 8);
    }
#else
    else {
      ip = get_match_fast(anchor + 6, ip_bound, ref + 6);
    }
#endif

    ip -= ipshift;
    int len = (int)(ip - anchor);
    if (len < minlen) {
      ip = anchor + 1;
      continue;
    }

    /* Each group of up to 32 literals needs one control byte. */
    unsigned literals = (unsigned)(anchor - lit_start);
    oc += (int32_t)(literals + (literals + MAX_COPY - 1) / MAX_COPY);

    /* encode the match */
    if (distance < MAX_DISTANCE) {
      if (len >= 7) {
        oc += ((len - 7) / 255) + 1;
      }
      oc += 2;
    }
    else {
      /* far away, but not yet in the another galaxy... */
      if (len >= 7) {
        oc += ((len - 7) / 255) + 1;
      }
      oc += 4;
    }

    /* update the hash at match boundary (guard 8-byte read against window end) */
    if (ip_end - ip >= 8) {
      hval = blosclz_hash6(ip, hashlog);
      htab[hval] = (uint32_t)(ip - ibase) + base;
    }
    ip += 2;
    lit_start = ip;
    /* Stop probing early once a 256-byte prefix already confirms compressibility
     * well above the highest level threshold (1.3x at clevel 1). The probe
     * counts the pending literal control byte in this estimate. */
    if (ip - ibase >= 256 && (ip - ibase) * 5 >= ((ptrdiff_t)oc + 1) * 8) {
      break;
    }
  }

  /* The probe includes an open literal control byte even at an exact group boundary. */
  unsigned literals = (unsigned)(ip - lit_start);
  oc += (int32_t)(literals + literals / MAX_COPY + 1);
  double ic = (double)(ip - ibase);
  return ic / (double)oc;
}


BLOSCLZ_ALWAYS_INLINE uint32_t htab_reset(uint32_t htab[], uint8_t hashlog, blosclz_state* state, int span,
                                          const int tagged) {
  if (!tagged) {
    memset(htab, 0, (1U << hashlog) * sizeof(uint32_t));
    /* untagged entries (< span) must look stale to the next tagged pass */
    if (state != NULL && state->base < (uint32_t)span) {
      state->base = (uint32_t)span;
    }
    return 0;
  }
  if (state->base > UINT32_MAX - (uint32_t)span) {
    memset(state->htab, 0, sizeof(state->htab));
    state->base = 0;
  }
  uint32_t base = state->base;
  state->base += (uint32_t)span;
  return base;
}

static const double probe_min_ratio[10] = {0, 1.3, 1.25, 1.2, 1.2, 1.2, 1.2, 1.15, 1.1, 1.0};
enum { PROBE_HASHLOG = 11, MATCH_SHIFT = 3 };
enum { BLOSCLZ_PROBE_HEAD = 2048, BLOSCLZ_PROBE_TAIL = 1024 };

BLOSCLZ_ALWAYS_INLINE int compress_impl(const int clevel, const void* input, int length, void* output,
                                        int maxout, uint32_t htab[], blosclz_state* state,
                                        const int tagged, const int use_htab16) {
  /* input and output buffer cannot be less than 16 and 66 bytes or we can get into trouble */
  if (length < 16 || maxout < 66) {
    return 0;
  }

  uint8_t* ibase = (uint8_t*)input;

  /* Keep match coverage and boundary positioning consistent across levels.
   * A shift of 4 truncates matches further and can disrupt periodic byte deltas,
   * reducing both compression ratio and speed on floating-point ramps. */
  const unsigned ipshift = MATCH_SHIFT;
  /* Use a uniform 6-byte minimum match (len >= 4) paired with 6-byte hashing.
   * Matching hash width to minlen eliminates short-match rejection thrashing
   * on low-cardinality shuffled streams and keeps clevel cratio monotonic. */
  const unsigned minlen = 4;

  /* Keep at least an 8 KB (2048-entry) hash table at low levels so periodic
   * shuffled byte streams (periods > 256 B) do not collapse, growing to 32 KB
   * at levels 6..9. Level 9 uses twice as many entries with 16-bit offsets. */
  static const uint8_t hashlog_[10] = {0, HASH_LOG - 3, HASH_LOG - 3, HASH_LOG - 3, HASH_LOG - 3,
                                       HASH_LOG - 2, HASH_LOG - 1, HASH_LOG - 1, HASH_LOG - 1, HASH_LOG};
  uint8_t hashlog = hashlog_[clevel];

  /* Miss skip acceleration:
   * - clevel 1..3 (fast): capped exponential ramp (misses += step up to max_step)
   *   so random spans inside mixed-entropy blocks (e.g. BITSHUFFLE LSB planes)
   *   are crossed quickly.
   * - clevel 4..9 (balanced/high-ratio): gentle linear ramp (misses++, max_step=0)
   *   preserving full compression ratio while backward match extension recovers
   *   any overshot prefix. */
  static const uint8_t skip_shift_[10] = {0, 4, 5, 5, 6, 6, 6, 6, 6, 6};
  static const uint16_t max_step_[10] = {0, 256, 256, 128, 0, 0, 0, 0, 0, 0};
  const unsigned skip_shift = skip_shift_[clevel];
  const unsigned max_step = max_step_[clevel];

  /* Discard probes with small compression ratios (too expensive).
   * At clevel == 9 (maximum effort, ratio-first), skip the probe so sparse-match
   * or middle-compressible streams are never falsely rejected. */
  uint32_t base;
  if (clevel < 9) {
    const double min_cratio = probe_min_ratio[clevel];
    /* Bounded head + tail entropy probing (up to 2 KB at head, plus 1 KB at tail
     * only if the head falls short).  Capping the probe avoids compressing half
     * of every stream twice at high levels, while checking the tail preserves
     * BITSHUFFLE blocks whose compressible MSB planes sit at the end.
     * Cap the probe table at 2048 entries (8 KB) so it fits in L1 cache and
     * keeps untagged resets cheap. */
    int head_len = length < BLOSCLZ_PROBE_HEAD ? length : BLOSCLZ_PROBE_HEAD;
    uint8_t probe_hashlog = hashlog > PROBE_HASHLOG ? PROBE_HASHLOG : hashlog;
    base = htab_reset(htab, probe_hashlog, state, head_len, tagged);
    double cratio = get_cratio(ibase, head_len, (int)minlen, (int)ipshift, htab, probe_hashlog, base, tagged);
    if (cratio < min_cratio && length > 4096) {
      int tail_len = BLOSCLZ_PROBE_TAIL;
      base = htab_reset(htab, probe_hashlog, state, tail_len, tagged);
      double tail_cratio = get_cratio(ibase + (length - tail_len), tail_len, (int)minlen, (int)ipshift,
                                      htab, probe_hashlog, base, tagged);
      if (tail_cratio > cratio) {
        cratio = tail_cratio;
      }
    }
    if (state != NULL) {
      /* Tagged lookups skip clearing the >= 8 KB table between compressible streams. */
      state->tagged = hashlog >= 11 && cratio >= min_cratio;
    }
    if (cratio < min_cratio) {
      goto out;
    }
  }

  uint8_t* ip = ibase + 4;
  uint8_t* lit_start = ibase;
  uint8_t* ip_bound = ibase + length - 1;
  uint8_t* ip_limit = ibase + length - 12;
  uint8_t* op = (uint8_t*)output;
  const uint8_t* op_limit = op + maxout;
  bool after_match = false;
  uint16_t* htab16 = (uint16_t*)htab;

  /* Initialize the hash table for the full pass */
  if (use_htab16) {
    if (state != NULL) {
      // Force a full reset before tagged lookups can read pairs of 16-bit offsets.
      state->tagged = 0;
      state->base = UINT32_MAX;
    }
    memset(htab16, 0, (1U << HASH_LOG) * sizeof(uint16_t));
    base = 0;
  } else {
    base = htab_reset(htab, hashlog, state, length, tagged);
  }

  /* main loop */
  while (BLOSCLZ_LIKELY(ip < ip_limit)) {
    const uint8_t* ref;
    unsigned distance;
    uint8_t* anchor;
    unsigned len;

    /* Immediately after a match (no pending literals), try the position
     * following the previous occurrence of the prefix at ip - 1. Hoisted out
     * of the miss loop so steady-state literal scans do not test after_match. */
    if (after_match) {
      after_match = false;
      anchor = ip;
      uint64_t seq = blosclz_readu64(anchor);
      uint32_t hval = blosclz_hash6_u64(seq, hashlog);
      uint32_t prevhash = blosclz_hash6(ip - 1, hashlog);
      const uint8_t *preferred = NULL;
      bool valid;
      if (use_htab16) {
        uint32_t pos = (uint32_t)(anchor - ibase);
        uint16_t prev_p = htab16[prevhash];
        htab16[prevhash] = (uint16_t)(pos - 1);
        uint16_t cand_dist = (uint16_t)(pos - 1 - prev_p);
        if (cand_dist != 0 && memcmp(anchor - cand_dist, anchor, 8) == 0) {
          preferred = anchor - cand_dist;
        }
        uint16_t prev_h = htab16[hval];
        htab16[hval] = (uint16_t)pos;
        distance = preferred ? cand_dist : (uint16_t)(pos - prev_h);
        ref = anchor - distance;
        valid = distance != 0;
      } else {
        const uint8_t *candidate = ibase + HTAB_GET(htab[prevhash], base) + 1;
        htab[prevhash] = (uint32_t)(ip - 1 - ibase) + base;
        if (candidate < ip && ip - candidate < MAX_FARDISTANCE &&
            memcmp(candidate, ip, 8) == 0) {
          preferred = candidate;
        }
        ref = preferred ? preferred : ibase + HTAB_GET(htab[hval], base);
        distance = (unsigned int)(anchor - ref);
        htab[hval] = (uint32_t)(anchor - ibase) + base;
        valid = distance != 0 && distance < MAX_FARDISTANCE;
      }
      if (valid) {
        /* The preferred candidate already matched all eight bytes. */
        uint64_t diff = preferred ? 0 : seq ^ blosclz_readu64(ref);
        if ((diff & BLOSCLZ_PREFIX6_MASK) == 0) {
#if !BLOSCLZ_BIG_ENDIAN && defined(BLOSCLZ_HAVE_CTZ64)
          /* The main loop guarantees 12 readable bytes. A mismatch in bytes 6..11
           * ends a short match, and there are no pending literals after a match. */
          uint64_t tail = blosclz_readu64(anchor + 4) ^ blosclz_readu64(ref + 4);
          if (distance <= MAX_DISTANCE && tail != 0) {
            len = 2 + (blosclz_ctz64(tail) >> 3);  /* Match length minus two. */
            distance--;
            ip = anchor + len;
            goto encode_match;
          }
#endif
          distance--;
          if (BLOSCLZ_UNLIKELY(!distance)) {
            ip = get_run_fast(anchor + 4, ip_bound, ref + 4);
          }
#if !BLOSCLZ_BIG_ENDIAN && defined(BLOSCLZ_HAVE_CTZ64)
          else if (diff != 0) {
            ip = anchor + (blosclz_ctz64(diff) >> 3) + 1;
          }
          else {
            ip = get_match_fast(anchor + 8, ip_bound, ref + 8);
          }
#else
          else {
            ip = get_match_fast(anchor + 6, ip_bound, ref + 6);
          }
#endif
          ip -= ipshift;
          len = (unsigned)(ip - anchor);
          if (len >= minlen && !(len <= 5 && distance >= MAX_DISTANCE)) {
            goto emit_match;
          }
        }
      }
      ip = anchor + 1;
    }

    {
      unsigned misses = 1U << skip_shift;
      /* Keep at least 4 leading literals so output[0] is always a literal token. */
      const uint8_t *back_limit = (lit_start > ibase) ? lit_start : (ibase + 4);

      /* Tight match-finding loop: defer literal copies until a match is found. */
      for (;;) {
        if (BLOSCLZ_UNLIKELY(ip >= ip_limit)) {
          goto tail;
        }
        anchor = ip;

        /* find potential match */
        uint64_t seq = blosclz_readu64(anchor);
        uint32_t hval = blosclz_hash6_u64(seq, hashlog);
        bool valid;
        if (use_htab16) {
          uint32_t pos = (uint32_t)(anchor - ibase);
          uint16_t prev = htab16[hval];
          htab16[hval] = (uint16_t)pos;
          distance = (uint16_t)(pos - prev);
          ref = anchor - distance;
          valid = distance != 0;
        } else {
          ref = ibase + HTAB_GET(htab[hval], base);

          /* calculate distance to the match */
          distance = (unsigned int)(anchor - ref);

          /* update hash table */
          htab[hval] = (uint32_t)(anchor - ibase) + base;
          valid = distance != 0 && distance < MAX_FARDISTANCE;
        }

        if (valid) {
          /* Verify all 6 bytes (minlen == 4) in one 64-bit XOR before match scan */
          uint64_t diff = seq ^ blosclz_readu64(ref);
          if ((diff & BLOSCLZ_PREFIX6_MASK) == 0) {
            uint8_t *orig_anchor = anchor;
            /* distance is biased */
            distance--;

            /* get runs or matches; zero distance means a run */
            if (BLOSCLZ_UNLIKELY(!distance)) {
              ip = get_run_fast(anchor + 4, ip_bound, ref + 4);
            }
#if !BLOSCLZ_BIG_ENDIAN && defined(BLOSCLZ_HAVE_CTZ64)
            else if (diff != 0) {
              ip = anchor + (blosclz_ctz64(diff) >> 3) + 1;
            }
            else {
              ip = get_match_fast(anchor + 8, ip_bound, ref + 8);
            }
#else
            else {
              ip = get_match_fast(anchor + 6, ip_bound, ref + 6);
            }
#endif

            /* Recover bytes skipped when a larger step lands inside a match. */
            if (BLOSCLZ_UNLIKELY(anchor > back_limit && ref > ibase && anchor[-1] == ref[-1])) {
              do {
                anchor--;
                ref--;
              } while (anchor > back_limit && ref > ibase && anchor[-1] == ref[-1]);
            }

            /* length is biased, '1' means a match of 3 bytes */
            ip -= ipshift;
            len = (unsigned)(ip - anchor);

            if (len >= minlen && !(len <= 5 && distance >= MAX_DISTANCE)) {
              break;
            }
            ip = orig_anchor + 1;
            continue;
          }
        }

        unsigned step = misses >> skip_shift;
        if (max_step != 0) {
          if (step >= max_step) {
            step = max_step;
          } else {
            misses += step;
          }
        } else {
          misses++;
        }
        ip = anchor + step;
      }
    }

emit_match:
    /* Emit pending literals in bulk */
    {
      size_t lit_len = (size_t)(anchor - lit_start);
      if (lit_len > 0) {
        if (lit_len < 32 && ip_bound - lit_start >= 31 && op_limit - op >= 33) {
          /* Use the spare capacity for a fixed-width copy of short literal runs. */
          *op++ = (uint8_t)(lit_len - 1);
          memcpy(op, lit_start, 32);
          op += lit_len;
        } else {
          op = emit_literals(op, op_limit, lit_start, lit_len);
        }
        if (BLOSCLZ_UNLIKELY(op == NULL)) {
          goto out;
        }
      }
    }

encode_match:
    /* encode the match */
    if (len >= 7) {
      op = emit_long_match(op, op_limit, len, distance);
      if (BLOSCLZ_UNLIKELY(op == NULL)) goto out;
    }
    else if (distance < MAX_DISTANCE) {
      MATCH_SHORT(op, op_limit, len, distance)
    }
    else {
      distance -= MAX_DISTANCE;
      MATCH_SHORT_FAR(op, op_limit, len, distance)
    }

    /* Advance past the biased match length.  Update the boundary hashes on
     * the next iteration, preserving the old ip-1 entry for the extra candidate. */
    ip += 2;
    lit_start = ip;
    after_match = true;
  }

tail:
  /* Emit left-over bytes as literals */
  {
    size_t lit_len = (size_t)(ip_bound - lit_start + 1);
    if (lit_len > 0) {
      op = emit_literals(op, op_limit, lit_start, lit_len);
      if (BLOSCLZ_UNLIKELY(op == NULL)) {
        goto out;
      }
    }
  }

  /* The first literal carries a marker above the length bits. */
  *(uint8_t*)output |= MAX_COPY;

  return (int)(op - (uint8_t*)output);

out:
  return 0;
}

/* clevel == 9 specialized encoder using a 32 KiB L1-resident 16-bit hash
 * table (16,384 buckets x uint16_t).  Removes HTAB_GET tagging and cuts hash
 * footprint in half while keeping all 2^14 buckets. */
BLOSCLZ_NOINLINE int compress_c9(const void* input, int length, void* output,
                                 int maxout, uint32_t htab[], blosclz_state* state, const int tagged) {
  return compress_impl(9, input, length, output, maxout, htab, state, tagged, 1);
}

BLOSCLZ_ALWAYS_INLINE int compress_dispatch(const int clevel, const void* input, int length,
                                            void* output, int maxout, uint32_t htab[],
                                            blosclz_state* state, const int tagged) {
  if (clevel == 9) {
    return compress_c9(input, length, output, maxout, htab, state, tagged);
  }
  return compress_impl(clevel, input, length, output, maxout, htab, state, tagged, 0);
}

/* Keep the fallback table off the stack when a worker has its own. */
BLOSCLZ_NOINLINE int compress_uncached(int clevel, const void* input, int length,
                                       void* output, int maxout) {
  uint32_t htab[1U << HASH_LOG];
  return compress_dispatch(clevel, input, length, output, maxout, htab, NULL, 0);
}

int blosclz_compress(int clevel, const void* input, int length,
                     void* output, int maxout, blosclz_state* state) {
#if defined(BLOSCLZ_AVX2_ENABLED) && !defined(__AVX2__)
  if (blosc_cpu_has_avx2()) {
    return blosclz_compress_avx2(clevel, input, length, output, maxout, state);
  }
#endif
  if (state == NULL) {
    return compress_uncached(clevel, input, length, output, maxout);
  }
  if (state->tagged) {
    return compress_dispatch(clevel, input, length, output, maxout, state->htab, state, 1);
  }
  return compress_dispatch(clevel, input, length, output, maxout, state->htab, state, 0);
}

#if defined(__aarch64__) || defined(_M_ARM64) || defined(__AVX2__) || defined(__SSSE3__)
static const uint8_t blosclz_repeat[16][16] = {
  {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15},
  {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
  {0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1},
  {0, 1, 2, 0, 1, 2, 0, 1, 2, 0, 1, 2, 0, 1, 2, 0},
  {0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3},
  {0, 1, 2, 3, 4, 0, 1, 2, 3, 4, 0, 1, 2, 3, 4, 0},
  {0, 1, 2, 3, 4, 5, 0, 1, 2, 3, 4, 5, 0, 1, 2, 3},
  {0, 1, 2, 3, 4, 5, 6, 0, 1, 2, 3, 4, 5, 6, 0, 1},
  {0, 1, 2, 3, 4, 5, 6, 7, 0, 1, 2, 3, 4, 5, 6, 7},
  {0, 1, 2, 3, 4, 5, 6, 7, 8, 0, 1, 2, 3, 4, 5, 6},
  {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 0, 1, 2, 3, 4, 5},
  {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 0, 1, 2, 3, 4},
  {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 0, 1, 2, 3},
  {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 0, 1, 2},
  {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 0, 1},
  {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 0},
};

BLOSCLZ_ALWAYS_INLINE void blosclz_copy_short_match(uint8_t *op, const uint8_t *ref, int32_t len) {
  ptrdiff_t dist = op - ref;
  /* Compute the repeat-table row branchlessly (row 0 is identity for dist >= 16)
   * so GCC does not emit a mispredicting branch on dist < 16. */
  size_t row = (size_t)dist & ((size_t)0 - (size_t)(dist < 16));
#if defined(__aarch64__) || defined(_M_ARM64)
  uint8x16_t index = vld1q_u8(blosclz_repeat[row]);
  vst1q_u8(op, vqtbl1q_u8(vld1q_u8(ref), index));
  if (len > 16) {
    vst1q_u8(op + 16, vqtbl1q_u8(vld1q_u8(ref + 16), index));
  }
#elif defined(__AVX2__) || defined(__SSSE3__)
  __m128i index = _mm_loadu_si128((const __m128i *)blosclz_repeat[row]);
  _mm_storeu_si128((__m128i *)op, _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)ref), index));
  if (len > 16) {
    _mm_storeu_si128((__m128i *)(op + 16), _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)(ref + 16)), index));
  }
#endif
}
#endif

BLOSCLZ_ALWAYS_INLINE void blosclz_copy_short_match_8(uint8_t *op, const uint8_t *ref, ptrdiff_t dist) {
#if defined(__aarch64__) || defined(_M_ARM64)
  uint8x16_t index = vld1q_u8(blosclz_repeat[dist]);
  vst1q_u8(op, vqtbl1q_u8(vld1q_u8(ref), index));
#elif defined(__AVX2__) || defined(__SSSE3__)
  __m128i index = _mm_loadu_si128((const __m128i *)blosclz_repeat[dist]);
  _mm_storeu_si128((__m128i *)op, _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)ref), index));
#else
  (void)dist;
  for (int32_t k = 0; k < 8; k++) {
    op[k] = ref[k];
  }
#endif
}

#if defined(__AVX2__)
/* x86-64 AVX2 match copier: uses 128B/64B/32B ordered vector copies with exact
 * overlapping 32B/16B tails (so end-of-stream matches need no slack and do not
 * fall back to scalar copy_match), inline AVX2 RLE fills up to 256B, 32B
 * doubling for 16..31-byte distances, and 16B doubling for 8..15-byte distances. */
BLOSCLZ_ALWAYS_INLINE uint8_t *blosclz_copy_match_avx2(
    uint8_t *op, const uint8_t *ref, int32_t len, uint8_t *op_limit) {
  ptrdiff_t dist = op - ref;
  uint8_t *end = op + len;

  if (dist >= 32) {
    /* Short match overcopies when output slack permits (subsequent tokens overwrite excess). */
    if (len <= 16 && op_limit - op >= 16) {
      _mm_storeu_si128((__m128i *)op, _mm_loadu_si128((const __m128i *)ref));
      return end;
    }
    if (len <= 32 && op_limit - op >= 32) {
      _mm256_storeu_si256((__m256i *)op, _mm256_loadu_si256((const __m256i *)ref));
      return end;
    }
    if (len <= 64 && op_limit - op >= 64) {
      _mm256_storeu_si256((__m256i *)op, _mm256_loadu_si256((const __m256i *)ref));
      _mm256_storeu_si256((__m256i *)(op + 32), _mm256_loadu_si256((const __m256i *)(ref + 32)));
      return end;
    }
    if (len >= 32) {
      uint8_t *cur = op;
      const uint8_t *src = ref;
      if (dist >= 128) {
        /* Non-overlapping 128B blocks: batch 4x32B loads before stores in 256B/128B steps. */
        while (cur + 256 <= end) {
          __m256i v0 = _mm256_loadu_si256((const __m256i *)src);
          __m256i v1 = _mm256_loadu_si256((const __m256i *)(src + 32));
          __m256i v2 = _mm256_loadu_si256((const __m256i *)(src + 64));
          __m256i v3 = _mm256_loadu_si256((const __m256i *)(src + 96));
          _mm256_storeu_si256((__m256i *)cur, v0);
          _mm256_storeu_si256((__m256i *)(cur + 32), v1);
          _mm256_storeu_si256((__m256i *)(cur + 64), v2);
          _mm256_storeu_si256((__m256i *)(cur + 96), v3);
          __m256i v4 = _mm256_loadu_si256((const __m256i *)(src + 128));
          __m256i v5 = _mm256_loadu_si256((const __m256i *)(src + 160));
          __m256i v6 = _mm256_loadu_si256((const __m256i *)(src + 192));
          __m256i v7 = _mm256_loadu_si256((const __m256i *)(src + 224));
          _mm256_storeu_si256((__m256i *)(cur + 128), v4);
          _mm256_storeu_si256((__m256i *)(cur + 160), v5);
          _mm256_storeu_si256((__m256i *)(cur + 192), v6);
          _mm256_storeu_si256((__m256i *)(cur + 224), v7);
          cur += 256;
          src += 256;
        }
        if (cur + 128 <= end) {
          __m256i v0 = _mm256_loadu_si256((const __m256i *)src);
          __m256i v1 = _mm256_loadu_si256((const __m256i *)(src + 32));
          __m256i v2 = _mm256_loadu_si256((const __m256i *)(src + 64));
          __m256i v3 = _mm256_loadu_si256((const __m256i *)(src + 96));
          _mm256_storeu_si256((__m256i *)cur, v0);
          _mm256_storeu_si256((__m256i *)(cur + 32), v1);
          _mm256_storeu_si256((__m256i *)(cur + 64), v2);
          _mm256_storeu_si256((__m256i *)(cur + 96), v3);
          cur += 128;
          src += 128;
        }
      }
      else {
        /* Keep each 32B load/store ordered so distances in [32, 128) propagate safely. */
        while (cur + 128 <= end) {
          _mm256_storeu_si256((__m256i *)cur, _mm256_loadu_si256((const __m256i *)src));
          _mm256_storeu_si256((__m256i *)(cur + 32), _mm256_loadu_si256((const __m256i *)(src + 32)));
          _mm256_storeu_si256((__m256i *)(cur + 64), _mm256_loadu_si256((const __m256i *)(src + 64)));
          _mm256_storeu_si256((__m256i *)(cur + 96), _mm256_loadu_si256((const __m256i *)(src + 96)));
          cur += 128;
          src += 128;
        }
      }
      /* Finish remaining <128B using 64B/32B steps and an exact overlapping 32B tail. */
      if (cur + 64 <= end) {
        _mm256_storeu_si256((__m256i *)cur, _mm256_loadu_si256((const __m256i *)src));
        _mm256_storeu_si256((__m256i *)(cur + 32), _mm256_loadu_si256((const __m256i *)(src + 32)));
        cur += 64;
        src += 64;
      }
      if (cur + 32 <= end) {
        _mm256_storeu_si256((__m256i *)cur, _mm256_loadu_si256((const __m256i *)src));
        cur += 32;
      }
      if (cur < end) {
        _mm256_storeu_si256((__m256i *)(end - 32), _mm256_loadu_si256((const __m256i *)(ref + len - 32)));
      }
      return end;
    }
    /* Exact 16..31-byte copy near end of buffer using two overlapping 16B stores. */
    if (len >= 16) {
      _mm_storeu_si128((__m128i *)op, _mm_loadu_si128((const __m128i *)ref));
      _mm_storeu_si128((__m128i *)(end - 16), _mm_loadu_si128((const __m128i *)(ref + len - 16)));
      return end;
    }
    return copy_match(op, ref, (unsigned)len);
  }

  if (dist >= 16) {
    /* 16..31-byte overlap distance: single 16B overcopy for short matches. */
    if (len <= 16 && op_limit - op >= 16) {
      _mm_storeu_si128((__m128i *)op, _mm_loadu_si128((const __m128i *)ref));
      return end;
    }
    if (len >= 32) {
      /* Seed first dist bytes so wide_dist = 2 * dist >= 32, enabling 32B AVX2 copies. */
      _mm_storeu_si128((__m128i *)op, _mm_loadu_si128((const __m128i *)ref));
      _mm_storeu_si128((__m128i *)(op + dist - 16), _mm_loadu_si128((const __m128i *)(ref + dist - 16)));
      uint8_t *cur = op + dist;
      const uint8_t *src = ref;
      ptrdiff_t wide_dist = dist * 2;
      while (cur + 64 <= end) {
        _mm256_storeu_si256((__m256i *)cur, _mm256_loadu_si256((const __m256i *)src));
        _mm256_storeu_si256((__m256i *)(cur + 32), _mm256_loadu_si256((const __m256i *)(src + 32)));
        cur += 64;
        src += 64;
      }
      if (cur + 32 <= end) {
        _mm256_storeu_si256((__m256i *)cur, _mm256_loadu_si256((const __m256i *)src));
        cur += 32;
        src += 32;
      }
      /* Overlapping 32B tail if the wide loop ran; otherwise finish safely with 16B ops. */
      if (cur < end) {
        if (cur > op + dist) {
          _mm256_storeu_si256((__m256i *)(end - 32), _mm256_loadu_si256((const __m256i *)(end - 32 - wide_dist)));
        }
        else {
          if (cur + 16 <= end) {
            _mm_storeu_si128((__m128i *)cur, _mm_loadu_si128((const __m128i *)src));
            cur += 16;
          }
          if (cur < end) {
            _mm_storeu_si128((__m128i *)(end - 16), _mm_loadu_si128((const __m128i *)(end - 16 - dist)));
          }
        }
      }
      return end;
    }
    /* Exact 16..31-byte copy with two overlapping 16B stores. */
    if (len >= 16) {
      _mm_storeu_si128((__m128i *)op, _mm_loadu_si128((const __m128i *)ref));
      if (len > 16) {
        _mm_storeu_si128((__m128i *)(end - 16), _mm_loadu_si128((const __m128i *)(ref + len - 16)));
      }
      return end;
    }
    return copy_match(op, ref, (unsigned)len);
  }

  if (dist == 1) {
    /* Inline AVX2 RLE fills up to 256B to avoid memset call overhead; longer runs use memset. */
    if (len <= 32 && op_limit - op >= 32) {
      _mm256_storeu_si256((__m256i *)op, _mm256_set1_epi8((char)*ref));
      return end;
    }
    if (len <= 64 && op_limit - op >= 64) {
      __m256i v = _mm256_set1_epi8((char)*ref);
      _mm256_storeu_si256((__m256i *)op, v);
      _mm256_storeu_si256((__m256i *)(op + 32), v);
      return end;
    }
    if (len >= 32 && len <= 256) {
      __m256i v = _mm256_set1_epi8((char)*ref);
      uint8_t *cur = op;
      while (cur + 64 <= end) {
        _mm256_storeu_si256((__m256i *)cur, v);
        _mm256_storeu_si256((__m256i *)(cur + 32), v);
        cur += 64;
      }
      if (cur + 32 <= end) {
        _mm256_storeu_si256((__m256i *)cur, v);
        cur += 32;
      }
      if (cur < end) {
        _mm256_storeu_si256((__m256i *)(end - 32), v);
      }
      return end;
    }
    memset(op, *ref, (size_t)len);
    return end;
  }

  if (dist >= 8) {
    /* 8..15-byte overlap distance: fast short copies, or double distance to >=16B for loops. */
    if (len <= dist && op_limit - op >= 16) {
      _mm_storeu_si128((__m128i *)op, _mm_loadu_si128((const __m128i *)ref));
      return end;
    }
    if (len <= 16 && op_limit - op >= 16) {
      memcpy(op, ref, 8);
      memcpy(op + 8, ref + 8, 8);
      return end;
    }
    if (len > 16) {
      /* Seed first dist bytes so wide_dist = 2 * dist >= 16. */
      _mm_storeu_si128((__m128i *)op, _mm_loadu_si128((const __m128i *)ref));
      uint8_t *cur = op + dist;
      const uint8_t *src = ref;
      ptrdiff_t wide_dist = dist * 2;
      while (cur + 16 <= end) {
        _mm_storeu_si128((__m128i *)cur, _mm_loadu_si128((const __m128i *)src));
        cur += 16;
        src += 16;
      }
      /* Finish tail via overlapping 16B copy if wide loop ran, else bytewise fallback. */
      if (cur < end) {
        if (cur > op + dist) {
          _mm_storeu_si128((__m128i *)(end - 16), _mm_loadu_si128((const __m128i *)(end - 16 - wide_dist)));
        }
        else {
          while (cur < end) {
            *cur++ = *src++;
          }
        }
      }
      return end;
    }
    return copy_match(op, ref, (unsigned)len);
  }

  if ((dist == 2 || dist == 4) && len >= 16) {
    __m256i v256;
    if (dist == 2) {
      int16_t pat2;
      memcpy(&pat2, ref, sizeof(pat2));
      v256 = _mm256_set1_epi16(pat2);
    }
    else {
      int32_t pat4;
      memcpy(&pat4, ref, sizeof(pat4));
      v256 = _mm256_set1_epi32(pat4);
    }
    __m128i v128 = _mm256_castsi256_si128(v256);
    uint8_t *cur = op;
    while (cur + 64 <= end) {
      _mm256_storeu_si256((__m256i *)cur, v256);
      _mm256_storeu_si256((__m256i *)(cur + 32), v256);
      cur += 64;
    }
    if (cur + 32 <= end) {
      _mm256_storeu_si256((__m256i *)cur, v256);
      cur += 32;
    }
    if (cur + 16 <= end) {
      _mm_storeu_si128((__m128i *)cur, v128);
      cur += 16;
    }
    if (cur < end) {
      if (op_limit - cur >= 16) {
        _mm_storeu_si128((__m128i *)cur, v128);
      }
      else {
        const uint8_t *tail_src = ref;
        while (cur < end) {
          *cur++ = *tail_src++;
        }
      }
    }
    return end;
  }

  return copy_match(op, ref, (unsigned)len);
}
#elif defined(__SSE2__) || defined(__x86_64__) || defined(_M_X64)
/* x86 SSE2 match copier: mirrors the ARM64 NEON fast paths using 128-bit XMM ops. */
BLOSCLZ_ALWAYS_INLINE uint8_t *blosclz_copy_match_sse2(
    uint8_t *op, const uint8_t *ref, int32_t len, uint8_t *op_limit) {
  ptrdiff_t dist = op - ref;
  uint8_t *end = op + len;

  if (dist >= 16) {
    /* Fast 16B overcopy for short matches when output slack allows. */
    if (len <= 16 && op_limit - op >= 16) {
      _mm_storeu_si128((__m128i *)op, _mm_loadu_si128((const __m128i *)ref));
      return end;
    }
    if (dist >= 32) {
      /* Fast 32B overcopy, or 64B/32B/16B vector copy with exact overlapping 16B tail. */
      if (len <= 32 && op_limit - op >= 32) {
        __m128i v0 = _mm_loadu_si128((const __m128i *)ref);
        __m128i v1 = _mm_loadu_si128((const __m128i *)(ref + 16));
        _mm_storeu_si128((__m128i *)op, v0);
        _mm_storeu_si128((__m128i *)(op + 16), v1);
        return end;
      }
      if (len >= 16) {
        uint8_t *cur = op;
        const uint8_t *src = ref;
        while (cur + 64 <= end) {
          __m128i v0 = _mm_loadu_si128((const __m128i *)src);
          __m128i v1 = _mm_loadu_si128((const __m128i *)(src + 16));
          _mm_storeu_si128((__m128i *)cur, v0);
          _mm_storeu_si128((__m128i *)(cur + 16), v1);
          __m128i v2 = _mm_loadu_si128((const __m128i *)(src + 32));
          __m128i v3 = _mm_loadu_si128((const __m128i *)(src + 48));
          _mm_storeu_si128((__m128i *)(cur + 32), v2);
          _mm_storeu_si128((__m128i *)(cur + 48), v3);
          cur += 64;
          src += 64;
        }
        if (cur + 32 <= end) {
          __m128i v0 = _mm_loadu_si128((const __m128i *)src);
          __m128i v1 = _mm_loadu_si128((const __m128i *)(src + 16));
          _mm_storeu_si128((__m128i *)cur, v0);
          _mm_storeu_si128((__m128i *)(cur + 16), v1);
          cur += 32;
          src += 32;
        }
        if (cur + 16 <= end) {
          _mm_storeu_si128((__m128i *)cur, _mm_loadu_si128((const __m128i *)src));
          cur += 16;
        }
        if (cur < end) {
          _mm_storeu_si128((__m128i *)(end - 16), _mm_loadu_si128((const __m128i *)(ref + len - 16)));
        }
        return end;
      }
      return copy_match(op, ref, (unsigned)len);
    }
    /* 16 <= dist < 32: ordered 16B stores so overlapping matches propagate safely. */
    if (len >= 16) {
      uint8_t *cur = op;
      const uint8_t *src = ref;
      while (cur + 32 <= end) {
        _mm_storeu_si128((__m128i *)cur, _mm_loadu_si128((const __m128i *)src));
        _mm_storeu_si128((__m128i *)(cur + 16), _mm_loadu_si128((const __m128i *)(src + 16)));
        cur += 32;
        src += 32;
      }
      if (cur + 16 <= end) {
        _mm_storeu_si128((__m128i *)cur, _mm_loadu_si128((const __m128i *)src));
        cur += 16;
      }
      if (cur < end) {
        _mm_storeu_si128((__m128i *)(end - 16), _mm_loadu_si128((const __m128i *)(ref + len - 16)));
      }
      return end;
    }
    return copy_match(op, ref, (unsigned)len);
  }

  if (dist == 1) {
    /* Inline SSE2 RLE fill for short runs <=32B; longer runs delegate to memset. */
    if (len <= 32 && op_limit - op >= 32) {
      __m128i v = _mm_set1_epi8((char)*ref);
      _mm_storeu_si128((__m128i *)op, v);
      if (len > 16) {
        _mm_storeu_si128((__m128i *)(op + 16), v);
      }
      return end;
    }
    memset(op, *ref, (size_t)len);
    return end;
  }

  if (dist >= 8) {
    /* 8..15-byte overlap distance: fast short copies, or double distance to >=16B for loops. */
    if (len <= dist && op_limit - op >= 16) {
      _mm_storeu_si128((__m128i *)op, _mm_loadu_si128((const __m128i *)ref));
      return end;
    }
    if (len <= 16 && op_limit - op >= 16) {
      memcpy(op, ref, 8);
      memcpy(op + 8, ref + 8, 8);
      return end;
    }
    if (len > 16) {
      /* Seed first dist bytes so wide_dist = 2 * dist >= 16. */
      _mm_storeu_si128((__m128i *)op, _mm_loadu_si128((const __m128i *)ref));
      uint8_t *cur = op + dist;
      const uint8_t *src = ref;
      ptrdiff_t wide_dist = dist * 2;
      while (cur + 16 <= end) {
        _mm_storeu_si128((__m128i *)cur, _mm_loadu_si128((const __m128i *)src));
        cur += 16;
        src += 16;
      }
      /* Finish tail via overlapping 16B copy if wide loop ran, else bytewise fallback. */
      if (cur < end) {
        if (cur > op + dist) {
          _mm_storeu_si128((__m128i *)(end - 16), _mm_loadu_si128((const __m128i *)(end - 16 - wide_dist)));
        }
        else {
          while (cur < end) {
            *cur++ = *src++;
          }
        }
      }
      return end;
    }
    return copy_match(op, ref, (unsigned)len);
  }

  if ((dist == 2 || dist == 4) && len >= 16) {
    __m128i v;
    if (dist == 2) {
      int16_t pat2;
      memcpy(&pat2, ref, sizeof(pat2));
      v = _mm_set1_epi16(pat2);
    }
    else {
      int32_t pat4;
      memcpy(&pat4, ref, sizeof(pat4));
      v = _mm_set1_epi32(pat4);
    }
    uint8_t *cur = op;
    while (cur + 32 <= end) {
      _mm_storeu_si128((__m128i *)cur, v);
      _mm_storeu_si128((__m128i *)(cur + 16), v);
      cur += 32;
    }
    if (cur + 16 <= end) {
      _mm_storeu_si128((__m128i *)cur, v);
      cur += 16;
    }
    if (cur < end) {
      if (op_limit - cur >= 16) {
        _mm_storeu_si128((__m128i *)cur, v);
      }
      else {
        const uint8_t *tail_src = ref;
        while (cur < end) {
          *cur++ = *tail_src++;
        }
      }
    }
    return end;
  }

  return copy_match(op, ref, (unsigned)len);
}
#endif

#if defined(__aarch64__) || defined(_M_ARM64)
/* ARM64 NEON match copier: uses 64B/32B/16B vector copies with exact
 * overlapping 16B tails (so end-of-stream matches need no slack and do not
 * fall back to scalar copy_match), table lookups for short matches, and 16B
 * doubling for 8..15-byte overlap distances. */
BLOSCLZ_ALWAYS_INLINE uint8_t *blosclz_copy_match_neon(
    uint8_t *op, const uint8_t *ref, int32_t len, uint8_t *op_limit) {
  ptrdiff_t dist = op - ref;
  uint8_t *end = op + len;

  if (dist >= 16) {
    if (dist >= 32) {
      if (len >= 16) {
        uint8_t *cur = op;
        const uint8_t *src = ref;
        while (cur + 64 <= end) {
          uint8x16_t v0 = vld1q_u8(src);
          uint8x16_t v1 = vld1q_u8(src + 16);
          vst1q_u8(cur, v0);
          vst1q_u8(cur + 16, v1);
          uint8x16_t v2 = vld1q_u8(src + 32);
          uint8x16_t v3 = vld1q_u8(src + 48);
          vst1q_u8(cur + 32, v2);
          vst1q_u8(cur + 48, v3);
          cur += 64;
          src += 64;
        }
        if (cur + 32 <= end) {
          uint8x16_t v0 = vld1q_u8(src);
          uint8x16_t v1 = vld1q_u8(src + 16);
          vst1q_u8(cur, v0);
          vst1q_u8(cur + 16, v1);
          cur += 32;
          src += 32;
        }
        if (cur + 16 <= end) {
          vst1q_u8(cur, vld1q_u8(src));
          cur += 16;
        }
        if (cur < end) {
          vst1q_u8(end - 16, vld1q_u8(ref + len - 16));
        }
        return end;
      }
      return copy_match(op, ref, (unsigned)len);
    }
    /* 16 <= dist < 32 */
    if (len >= 16) {
      uint8_t *cur = op;
      const uint8_t *src = ref;
      while (cur + 32 <= end) {
        vst1q_u8(cur, vld1q_u8(src));
        vst1q_u8(cur + 16, vld1q_u8(src + 16));
        cur += 32;
        src += 32;
      }
      if (cur + 16 <= end) {
        vst1q_u8(cur, vld1q_u8(src));
        cur += 16;
      }
      if (cur < end) {
        vst1q_u8(end - 16, vld1q_u8(ref + len - 16));
      }
      return end;
    }
    return copy_match(op, ref, (unsigned)len);
  }

  if (dist == 1) {
    memset(op, *ref, (size_t)len);
    return end;
  }

  if (dist >= 8) {
    if (len <= dist && op_limit - op >= 16) {
      vst1q_u8(op, vld1q_u8(ref));
      return end;
    }
    if (len <= 16 && op_limit - op >= 16) {
      memcpy(op, ref, 8);
      memcpy(op + 8, ref + 8, 8);
      return end;
    }
    if (len > 16) {
      /* Seed first dist bytes so wide_dist = 2 * dist >= 16. */
      vst1q_u8(op, vld1q_u8(ref));
      uint8_t *cur = op + dist;
      const uint8_t *src = ref;
      ptrdiff_t wide_dist = dist * 2;
      while (cur + 16 <= end) {
        vst1q_u8(cur, vld1q_u8(src));
        cur += 16;
        src += 16;
      }
      if (cur < end) {
        if (cur > op + dist) {
          vst1q_u8(end - 16, vld1q_u8(end - 16 - wide_dist));
        }
        else {
          while (cur < end) {
            *cur++ = *src++;
          }
        }
      }
      return end;
    }
    return copy_match(op, ref, (unsigned)len);
  }

  if ((dist == 2 || dist == 4) && len >= 16) {
    uint8x16_t v;
    if (dist == 2) {
      uint16_t pat2;
      memcpy(&pat2, ref, sizeof(pat2));
      v = vreinterpretq_u8_u16(vdupq_n_u16(pat2));
    }
    else {
      uint32_t pat4;
      memcpy(&pat4, ref, sizeof(pat4));
      v = vreinterpretq_u8_u32(vdupq_n_u32(pat4));
    }
    uint8_t *cur = op;
    while (cur + 32 <= end) {
      vst1q_u8(cur, v);
      vst1q_u8(cur + 16, v);
      cur += 32;
    }
    if (cur + 16 <= end) {
      vst1q_u8(cur, v);
      cur += 16;
    }
    if (cur < end) {
      if (op_limit - cur >= 16) {
        vst1q_u8(cur, v);
      }
      else {
        const uint8_t *tail_src = ref;
        while (cur < end) {
          *cur++ = *tail_src++;
        }
      }
    }
    return end;
  }

  return copy_match(op, ref, (unsigned)len);
}
#endif

#if defined(__GNUC__) || defined(__clang__)
#define DECODE_LIKELY(c)   __builtin_expect(!!(c), 1)
#define DECODE_UNLIKELY(c) __builtin_expect(!!(c), 0)
#else
#define DECODE_LIKELY(c)   (c)
#define DECODE_UNLIKELY(c) (c)
#endif

#if !defined(__aarch64__) && !defined(_M_ARM64) && !defined(__AVX2__) && !defined(__SSE2__) && !defined(__x86_64__) && !defined(_M_X64)
// LZ4 wildCopy which can reach excellent copy bandwidth (even if insecure)
static inline void wild_copy(uint8_t *out, const uint8_t* from, uint8_t* end) {
  uint8_t* d = out;
  const uint8_t* s = from;
  uint8_t* const e = end;

  do { memcpy(d,s,8); d+=8; s+=8; } while (d<e);
}
#endif

/* Keep this loop out of the hot decoder. Each memcpy reads only previously
 * decoded bytes, so its source and destination are disjoint. */
BLOSCLZ_NOINLINE uint8_t *blosclz_copy_match_grow(
    uint8_t *op, const uint8_t *ref, int32_t len) {
  uint8_t *end = op + len;
  size_t left = (size_t)len;
  while (left > (size_t)(op - ref)) {
    size_t available = (size_t)(op - ref);
    memcpy(op, ref, available);
    op += available;
    left -= available;
    /* Below 2 KiB, keep ref fixed so the copy distance doubles. */
    if (available >= 2 * 1024) {
      ref += available;
    }
  }
  memcpy(op, ref, left);
  return end;
}

BLOSCLZ_ALWAYS_INLINE uint8_t *blosclz_copy_match_dispatch(
    uint8_t *op, const uint8_t *ref, int32_t len, uint8_t *op_limit) {
#if defined(__AVX2__)
  if (len <= 32 && op_limit - op >= 32) {
    ptrdiff_t dist = op - ref;
    if (dist >= 32) {
      _mm256_storeu_si256((__m256i *)op, _mm256_loadu_si256((const __m256i *)ref));
    } else if (len <= 16 && dist >= 16) {
      _mm_storeu_si128((__m128i *)op, _mm_loadu_si128((const __m128i *)ref));
    } else {
      blosclz_copy_short_match(op, ref, len);
    }
    return op + len;
  }
#elif defined(__SSE2__) || defined(__x86_64__) || defined(_M_X64)
#if defined(__SSSE3__)
  if (len <= 32 && op_limit - op >= 32) {
    blosclz_copy_short_match(op, ref, len);
    return op + len;
  }
#endif
#elif defined(__aarch64__) || defined(_M_ARM64)
  if (len <= 32 && op_limit - op >= 32) {
    blosclz_copy_short_match(op, ref, len);
    return op + len;
  }
#endif

  /* Growing the distance avoids repeatedly loading just-written bytes on long,
   * nearby matches. The SIMD paths already fill 1-, 2-, and 4-byte patterns. */
  if (DECODE_UNLIKELY(len > 4 * 1024)) {
    ptrdiff_t dist = op - ref;
    if (dist <= 128 && dist != 1 && dist != 2 && dist != 4) {
      return blosclz_copy_match_grow(op, ref, len);
    }
  }

#if defined(__AVX2__)
  return blosclz_copy_match_avx2(op, ref, len, op_limit);
#elif defined(__SSE2__) || defined(__x86_64__) || defined(_M_X64)
  return blosclz_copy_match_sse2(op, ref, len, op_limit);
#elif defined(__aarch64__) || defined(_M_ARM64)
  return blosclz_copy_match_neon(op, ref, len, op_limit);
#else
  if (ref == op - 1) {
    /* optimized copy for a run */
    memset(op, *ref, (size_t)len);
    return op + len;
  }
  else if ((op - ref >= 8) && (op_limit - op - len >= 8)) {
    /* copy with an overlap not larger than 8 */
    wild_copy(op, ref, op + len);
    return op + len;
  }
  else {
    return copy_match(op, ref, (unsigned)len);
  }
#endif
}

BLOSCLZ_NOINLINE const uint8_t *blosclz_decode_ext_len(
    const uint8_t *ip, const uint8_t *ip_limit, int32_t *len_inout, int maxout) {
  int32_t len = *len_inout;
  uint8_t code;

  while (ip_limit - ip >= 9) {
    uint64_t extensions;
    memcpy(&extensions, ip, sizeof(extensions));
    if (extensions != UINT64_MAX) {
      break;
    }
    if (DECODE_UNLIKELY(len > maxout - 8 * 255)) {
      return NULL;
    }
    len += 8 * 255;
    ip += 8;
  }
  do {
    if (DECODE_UNLIKELY(ip_limit - ip < 2)) {
      return NULL;
    }
    code = *ip++;
    /* Guard before the addition so that `len` can never wrap past INT32_MAX. */
    if (DECODE_UNLIKELY(len > maxout - code)) {
      return NULL;
    }
    len += code;
  } while (code == 255);

  *len_inout = len;
  return ip;
}

BLOSCLZ_NOINLINE int blosclz_decompress_tail(
    const uint8_t *ip, const uint8_t *ip_limit, uint8_t *op,
    uint8_t *out_base, uint8_t *op_limit, int maxout, uint32_t ctrl) {
  while (1) {
    if (ctrl >= MAX_COPY) {
      // match
      int32_t len = (int32_t)(ctrl >> 5U) - 1;
      int32_t ofs = (int32_t)(ctrl & 31U) << 8U;
      uint8_t code;
      const uint8_t *ref;

      if (len == 6) {
        ip = blosclz_decode_ext_len(ip, ip_limit, &len, maxout - 3);
        if (BLOSCLZ_UNLIKELY(ip == NULL)) {
          return 0;
        }
      }
      else {
        if (BLOSCLZ_UNLIKELY(ip_limit - ip < 2)) {
          return 0;
        }
      }
      code = *ip++;
      len += 3;
      ofs += code;

      /* match from 16-bit distance: ofs == (31 << 8) && code == 255 iff ofs + code == MAX_DISTANCE */
      if (BLOSCLZ_UNLIKELY(ofs == MAX_DISTANCE)) {
        if (ip_limit - ip < 2) {
          return 0;
        }
        ofs = (*ip++) << 8U;
        ofs += *ip++;
        ofs += MAX_DISTANCE;
      }
      if (BLOSCLZ_UNLIKELY(len > op_limit - op)) {
        return 0;
      }

      if (BLOSCLZ_UNLIKELY(op - out_base <= ofs)) {
        return 0;
      }

      /* BloscLZ streams end with a literal run. */
      if (BLOSCLZ_UNLIKELY(ip >= ip_limit)) {
        return 0;
      }
      ctrl = *ip++;
      ref = op - ofs - 1;
      op = blosclz_copy_match_dispatch(op, ref, len, op_limit);
    }
    else {
      // literal
      ctrl++;
      if (BLOSCLZ_UNLIKELY(ctrl > op_limit - op || ctrl > ip_limit - ip)) {
        return 0;
      }
      memcpy(op, ip, ctrl);
      op += ctrl; ip += ctrl;

      if (BLOSCLZ_UNLIKELY(ip >= ip_limit)) break;
      ctrl = *ip++;
    }
  }

  return (int)(op - out_base);
}

int blosclz_decompress(const void* input, int length, void* output, int maxout) {
#if defined(BLOSCLZ_AVX2_ENABLED) && !defined(__AVX2__)
  if (blosc_cpu_has_avx2()) {
    return blosclz_decompress_avx2(input, length, output, maxout);
  }
#endif
  if (BLOSCLZ_UNLIKELY(length <= 0 || maxout <= 0)) {
    return 0;
  }
  const uint8_t* ip = (const uint8_t*)input;
  const uint8_t* ip_limit = ip + length;
  uint8_t* op = (uint8_t*)output;
  uint8_t* const out_base = op;
  uint32_t ctrl;
  uint8_t* op_limit = op + maxout;
  const uint32_t copy = MAX_COPY;
  ctrl = (*ip++) & (copy - 1);

  /* Leave room for one full literal copy and the following match. */
  if (DECODE_LIKELY(length >= (int)copy + 8 && maxout >= (int)copy + 32)) {
    const uint8_t* const ip_fast_limit = ip_limit - (copy + 6);
    const uint8_t* const op_fast_limit = op_limit - (copy + 32);
    while (ip < ip_fast_limit && op < op_fast_limit) {
      if (ctrl < copy) {
        uint32_t lit_len = ctrl + 1U;
        memcpy(op, ip, copy);
        op += lit_len;
        ip += lit_len;
        ctrl = *ip++;
        if (DECODE_UNLIKELY(ctrl < copy)) {
          continue;
        }
      }
      /* At this point: ctrl >= copy, ip_limit - ip >= 6, op_limit - op >= 33. */
      if (DECODE_LIKELY(ctrl < 224)) {
        int32_t len = (int32_t)(ctrl >> 5U) + 2;
        int32_t ofs = ((int32_t)(ctrl & 31U) << 8U) + *ip++;
        if (DECODE_UNLIKELY(ofs == MAX_DISTANCE)) {
          ofs = (((int32_t)ip[0] << 8U) | ip[1]) + MAX_DISTANCE;
          ip += 2;
        }
        if (DECODE_UNLIKELY((size_t)(op - out_base) <= (size_t)ofs)) {
          return 0;
        }
        const uint8_t* ref = op - ofs - 1;
        ctrl = *ip++;
        if (DECODE_LIKELY(ofs >= 7)) {
          memcpy(op, ref, 8);
        } else {
          blosclz_copy_short_match_8(op, ref, (ptrdiff_t)ofs + 1);
        }
        op += len;
        continue;
      }

      /* Long match: len >= 9 */
      {
        int32_t len = (int32_t)(ctrl >> 5U) - 1;
        int32_t ofs = (int32_t)(ctrl & 31U) << 8U;
        uint8_t code = *ip++;
        const uint8_t* ref;

        if (DECODE_LIKELY(code != 255)) {
          len += code;
        }
        else {
          ip = blosclz_decode_ext_len(ip - 1, ip_limit, &len, maxout - 3);
          if (DECODE_UNLIKELY(ip == NULL)) {
            return 0;
          }
        }

        if (DECODE_UNLIKELY(ip >= ip_limit)) {
          return 0;
        }
        code = *ip++;
        len += 3;
        ofs += code;

        if (DECODE_UNLIKELY(ofs == MAX_DISTANCE)) {
          if (DECODE_UNLIKELY(ip_limit - ip < 2)) {
            return 0;
          }
          ofs = (((int32_t)ip[0] << 8U) | ip[1]) + MAX_DISTANCE;
          ip += 2;
        }
        if (DECODE_UNLIKELY(len > op_limit - op)) {
          return 0;
        }
        if (DECODE_UNLIKELY((size_t)(op - out_base) <= (size_t)ofs)) {
          return 0;
        }
        ref = op - ofs - 1;
        if (DECODE_UNLIKELY(ip >= ip_limit)) {
          return 0;
        }
        ctrl = *ip++;
        op = blosclz_copy_match_dispatch(op, ref, len, op_limit);
      }
    }
  }

  return blosclz_decompress_tail(ip, ip_limit, op, out_base, op_limit, maxout, ctrl);
}
