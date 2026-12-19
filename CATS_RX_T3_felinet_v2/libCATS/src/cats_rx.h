/* cats_rx.h - small C wrapper around libCATS for the CATS receiver sketch (PE2BZ).
 * Safe to include from C++ (.ino): it does not pull in the libCATS headers,
 * whose error.h defines a macro named "throw". */
#ifndef CATS_RX_H
#define CATS_RX_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Decode one received CATS payload (the L bytes after the 2-byte length field).
 * buf is modified in place. A readable summary is written to out.
 * Returns 1 on success, 0 on failure (reason in out).
 * parity_errors receives the number of LDPC parity bits that did not match. */
int cats_rx_decode(uint8_t* buf, size_t len, char* out, size_t outlen, int* parity_errors,
                   size_t* semi_len);
/* On success, buf[0..*semi_len) holds the semi-encoded packet (whiskers + CRC),
 * which is what FELINET expects as PacketIn.raw. */

#ifdef __cplusplus
}
#endif
#endif
