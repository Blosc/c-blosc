/*********************************************************************
  Blosc - Blocked Shuffling and Compression Library

  Copyright (c) 2026  Blosc Development Team <blosc@blosc.org>
  https://blosc.org
  License: BSD 3-Clause (see LICENSE.txt)

  See LICENSE.txt for details about copyright and rights to use.
**********************************************************************/

/* Compile the BloscLZ codec in its own AVX2 translation unit.
 * Callers must verify runtime CPUID/OSXSAVE support before invoking it. */
#if defined(__AVX2__)
#define blosclz_compress blosclz_compress_avx2
#define blosclz_decompress blosclz_decompress_avx2
#include "blosclz.c"
#endif
