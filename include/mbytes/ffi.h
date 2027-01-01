#ifndef MBYTES_FFI_H
#define MBYTES_FFI_H

#include <stddef.h>

#ifdef __cplusplus
#define MBYTES_NOEXCEPT noexcept
extern "C" {
#else
#define MBYTES_NOEXCEPT
#endif

// Use tokens from mbytes or zero-initialize an empty token. A non-null owner
// represents one live reference. Keep it opaque and transfer or drop it once.
// Plain assignment transfers ownership only if the source is then discarded.
// An immutable view may shrink to any subrange of the exported bytes.
typedef struct mbytes_raw {
  const unsigned char *data;
  size_t size;
  void *owner;
} mbytes_raw;

// Keep data and capacity fixed. Only the first size bytes are readable.
// Initialize bytes before increasing size and keep size <= capacity.
// The writer has exclusive access until transfer, freeze or drop.
typedef struct mbytes_mut_raw {
  unsigned char *data;
  size_t size;
  size_t capacity;
  void *owner;
} mbytes_mut_raw;

// All functions require a valid token pointer. Clone leaves src intact.
mbytes_raw mbytes_raw_clone(const mbytes_raw *src) MBYTES_NOEXCEPT;

// These operations consume and clear the supplied token.
void mbytes_raw_drop(mbytes_raw *src) MBYTES_NOEXCEPT;
void mbytes_mut_raw_drop(mbytes_mut_raw *src) MBYTES_NOEXCEPT;
mbytes_raw mbytes_mut_raw_freeze(mbytes_mut_raw *src) MBYTES_NOEXCEPT;

#ifdef __cplusplus
}
#endif
#undef MBYTES_NOEXCEPT
#endif
