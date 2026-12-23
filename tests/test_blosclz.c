/*********************************************************************
  Blosc - Blocked Shuffling and Compression Library

  Copyright (c) 2026  The Blosc Developers <blosc@blosc.org>
  License: BSD 3-Clause (see LICENSE.txt)
**********************************************************************/

#include "test_common.h"
#include "../blosc/blosclz.h"

int main(void) {
  /* Switching from 16-bit offsets at level 9 to successively larger
     tables must never expose an offset from an earlier block. */
  const int levels[] = {9, 1, 5, 2, 8, 3, 7, 4, 6};
  static blosclz_state state;
  uint8_t src[16000], plain[sizeof(src)], cached[sizeof(src)], decoded[sizeof(src)];

  for (size_t i = 0; i < sizeof(src); i++) {
    src[i] = (uint8_t)(i / 8 + 18);
  }
  for (size_t i = 0; i < sizeof(levels) / sizeof(levels[0]); i++) {
    int level = levels[i];
    int n = blosclz_compress(level, src, sizeof(src), plain, sizeof(plain), NULL);
    int m = blosclz_compress(level, src, sizeof(src), cached, sizeof(cached), &state);
    if (n <= 0 || m != n || memcmp(plain, cached, n) != 0 ||
        blosclz_decompress(cached, m, decoded, sizeof(decoded)) != sizeof(src) ||
        memcmp(src, decoded, sizeof(src)) != 0 ||
        blosclz_decompress(cached, m, decoded, sizeof(decoded) - 1) != 0) {
      printf("BloscLZ state or roundtrip failure at level %d\n", level);
      return EXIT_FAILURE;
    }
  }

  /* A legacy distance-three match spanning more than 4 KiB, then a literal. */
  const uint8_t stream[] = {
    0x22, 'a', 'b', 'c', 0xe0,
    255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255,
    15, 2, 0, '!'
  };
  const int size = 3 + 9 + 16 * 255 + 15 + 1;
  for (int i = 0; i < size - 1; i++) {
    src[i] = "abc"[i % 3];
  }
  src[size - 1] = '!';
  if (blosclz_decompress(stream, sizeof(stream), decoded, size) != size ||
      memcmp(decoded, src, size) != 0 ||
      blosclz_decompress(stream, sizeof(stream) - 1, decoded, size) != 0 ||
      blosclz_decompress(stream, sizeof(stream) - 2, decoded, size) != 0) {
    printf("BloscLZ long match failure\n");
    return EXIT_FAILURE;
  }

  /* Repeat the missing final literal case with enough input for the fast loop. */
  uint8_t fast_stream[40] = {0x20, 'a', 0xe0};
  memset(fast_stream + 3, 255, sizeof(fast_stream) - 5);  /* Leave length terminator and offset zero. */
  if (blosclz_decompress(fast_stream, sizeof(fast_stream), decoded, sizeof(decoded)) != 0) {
    printf("BloscLZ accepted a final match in the fast loop\n");
    return EXIT_FAILURE;
  }
  return EXIT_SUCCESS;
}
