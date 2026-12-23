/*********************************************************************
  Blosc - Blocked Shuffling and Compression Library

  Copyright (c) 2021  The Blosc Developers <blosc@blosc.org>
  https://blosc.org
  License: BSD 3-Clause (see LICENSE.txt)

  See LICENSE.txt for details about copyright and rights to use.
**********************************************************************/

/*********************************************************************
  The code in this file is heavily based on FastLZ, a lightning-fast
  lossless compression library.  See LICENSES/FASTLZ.txt for details
  about copyright and rights to use.
**********************************************************************/


#ifndef BLOSCLZ_H
#define BLOSCLZ_H

#include "blosc-common.h"

#if defined (__cplusplus)
extern "C" {
#endif

#define BLOSCLZ_VERSION_STRING "2.7.3"

/* Per-thread hash table reused across (independent) blocks, avoiding the
 * table memsets and the 64 KB stack frame.  Must be zero-initialized. */
typedef struct {
  uint32_t base;    /* entries below base are stale (from previous blocks) */
  uint32_t tagged;  /* use base tags instead of clearing (hint from last probe) */
  uint32_t htab[1U << 14];
} blosclz_state;


/**
  Compress length bytes at level 1 through 9. Return the compressed size,
  or 0 if the input is incompressible or the output does not fit in maxout.
  The minimum input and output sizes are 16 and 66 bytes, respectively.

  Pass a zero-initialized state for reuse across independent blocks on one
  thread, or NULL for a single call.

  The input buffer and the output buffer can not overlap.
*/

BLOSC_NO_EXPORT int blosclz_compress(int clevel, const void* input, int length,
                                     void* output, int maxout, blosclz_state* state);

/**
  Decompress a block of compressed data and returns the size of the
  decompressed block. If error occurs, e.g. the compressed data is
  corrupted or the output buffer is not large enough, then 0 (zero)
  will be returned instead.

  The input buffer and the output buffer can not overlap.

  Decompression is memory safe and guaranteed not to write the output buffer
  more than what is specified in maxout.
 */

BLOSC_NO_EXPORT int blosclz_decompress(const void* input, int length, void* output, int maxout);

#if defined (__cplusplus)
}
#endif

#endif /* BLOSCLZ_H */
