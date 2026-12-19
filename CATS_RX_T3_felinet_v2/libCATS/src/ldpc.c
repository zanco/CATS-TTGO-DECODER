#include "cats/ldpc.h"
#include "cats/util.h"
#include "cats/error.h"
#include "cats/ldpc_matrices.h"

#include <string.h>
#include <stdlib.h>
#include <stddef.h>
#include <assert.h>

// Temporary: Will replace pick_code once decoding is implemented
static cats_ldpc_code* ldpc_pick_code_2(const size_t len)
{
    if(len >= 512) {
        return &tm8192;
    }
    else if(len >= 128) {
        return &tm2048;
    }
    else if(len >= 32) {
        return &tc512;
    }
    else if(len >= 16) {
        return &tc256;
    }
    else {
        return &tc128;
    }
}

static size_t ldpc_encode_chunk(const uint8_t* data, const cats_ldpc_code* code, uint8_t* parity_out)
{
    // Code parameters
    const int data_length_bits = code->data_length_bits;
    const int parity_length_bits = code->code_length_bits - code->data_length_bits;
    const int circ_size = code->circulant_size;
    const uint64_t* gc = code->matrix;
    const int row_len = parity_length_bits / 64;

    memset(parity_out, 0x00, parity_length_bits / 8);

    for (int offset = 0; offset < circ_size; offset++) {
        for (int crow = 0; crow < data_length_bits / circ_size; crow++) {
            const int bit = crow * circ_size + offset;
            if(GET_BIT(data[bit / 8], bit % 8)) {
                for (int idx = 0; idx < row_len; idx++) {
                    uint64_t circ = gc[(crow * row_len) + idx];
                    for(int j = 0; j < 8; j++) {
                        parity_out[idx*8 + j] ^= (uint8_t)(circ >> ((7 - j) * 8));
                    }
                }
            }
        }

        for (int block = 0; block < parity_length_bits / circ_size; block++) {
            uint8_t* parity_block = &parity_out[block * circ_size / 8];
            uint8_t carry = parity_block[0] >> 7;
            for (int x = (circ_size / 8) - 1; x >= 0; x--) {
                uint8_t c = parity_block[x] >> 7;
                parity_block[x] = (parity_block[x] << 1) | carry;
                carry = c;
            }
        }
    }

    return parity_length_bits / 8;
}

size_t cats_ldpc_encode(uint8_t* data, size_t len)
{
    assert(len < 4096); // 8192??

    // Enough temp space to support the largest LDPC code; TM8192
    uint8_t parity[512];

    // Split data into blocks and encode each block
    int i = 0;
    while(i < len) {
        const int remaining_bytes = len - i;
        const cats_ldpc_code* code = ldpc_pick_code_2(remaining_bytes);
        const int data_length = code->data_length_bits / 8;

        uint8_t chunk[data_length];
        memset(chunk, 0xAA, data_length);
        memcpy(chunk, data + i, (remaining_bytes < data_length) ? remaining_bytes : data_length);

        const size_t parity_len = ldpc_encode_chunk(chunk, code, parity);
        memcpy(data + len + i, parity, parity_len); // Parity

        i += data_length;
    }

    const int new_len = (len*2) + (i-len) + 2; // (Data + Parity) + (Padded parity) + (Length)
    data[new_len - 2] = len;
    data[new_len - 1] = len >> 8;

    return new_len;
}

/*
 * Arduino/ESP32 port note (PE2BZ):
 * The original libCATS decoder uses the Rust labrador-ldpc crate (bit-flipping
 * LDPC decoder), which cannot be built in the Arduino IDE. This replacement uses
 * the systematic structure of the code instead:
 *  - re-encode the received data part of each block and compare with the
 *    received parity (the "syndrome");
 *  - up to PARITY_TOL wrong parity bits are accepted as errors in the parity part;
 *  - otherwise it tries flipping 1 data bit, and for small blocks (k <= 256 bits)
 *    also 2 data bits, and keeps a flip that brings the syndrome down to PARITY_TOL.
 * This corrects a few bit errors per block, less than a real LDPC decoder.
 * cats_ldpc_parity_errors = total parity bits still wrong (0 = clean packet),
 * cats_ldpc_corrected = number of data bits corrected.
 */
#define PARITY_TOL 3
int cats_ldpc_parity_errors = 0;
int cats_ldpc_corrected = 0;

static int popcount8(uint8_t x)
{
    int n = 0;
    while(x) { n += x & 1; x >>= 1; }
    return n;
}

static int weight(const uint8_t* a, const uint8_t* b, size_t n)
{
    int w = 0;
    for(size_t k = 0; k < n; k++) w += popcount8(a[k] ^ b[k]);
    return w;
}

/* parity contribution of a single data bit (the code is linear) */
static void unit_parity(const cats_ldpc_code* code, size_t bit, uint8_t* tmp, uint8_t* out)
{
    const size_t dl = code->data_length_bits / 8;
    memset(tmp, 0, dl);
    tmp[bit / 8] = 0x80 >> (bit % 8);
    ldpc_encode_chunk(tmp, code, out);
}

size_t cats_ldpc_decode(uint8_t* buf, size_t buf_len)
{
    cats_ldpc_parity_errors = 0;
    cats_ldpc_corrected = 0;
    if(buf_len <= 2) {
        throw(LDPC_DECODE_FAIL);
    }

    const uint16_t len = (buf[buf_len - 1] << 8) | buf[buf_len - 2];
    if(len == 0 || len >= buf_len) {
        throw(LDPC_DECODE_FAIL);
    }

    uint8_t parity[512];
    uint8_t col[512];
    size_t i = 0;
    while(i < len) {
        const size_t remaining_bytes = len - i;
        const cats_ldpc_code* code = ldpc_pick_code_2(remaining_bytes);
        const size_t data_length = code->data_length_bits / 8;
        const size_t parity_length = (code->code_length_bits - code->data_length_bits) / 8;
        const size_t use = (remaining_bytes < data_length) ? remaining_bytes : data_length;
        const size_t kbits = use * 8;   /* only real data bits can be wrong, padding is known */

        const size_t p_off = len + i;
        if(p_off + parity_length > buf_len - 2) {
            throw(LDPC_DECODE_FAIL); /* truncated packet */
        }
        const uint8_t* rx_par = buf + p_off;

        uint8_t chunk[data_length];
        uint8_t tmp[data_length];
        memset(chunk, 0xAA, data_length);
        memcpy(chunk, buf + i, use);
        ldpc_encode_chunk(chunk, code, parity);

        /* syndrome = recomputed parity XOR received parity */
        uint8_t syn[512];
        for(size_t k = 0; k < parity_length; k++) syn[k] = parity[k] ^ rx_par[k];
        int w0 = 0;
        for(size_t k = 0; k < parity_length; k++) w0 += popcount8(syn[k]);

        if(w0 > PARITY_TOL) {
            int best_w = w0;
            long best_a = -1, best_b = -1;

            /* single data-bit errors */
            for(size_t b = 0; b < kbits && best_w > PARITY_TOL; b++) {
                unit_parity(code, b, tmp, col);
                int w = weight(syn, col, parity_length);
                if(w < best_w) { best_w = w; best_a = (long)b; best_b = -1; }
            }

            /* double data-bit errors, small blocks only */
            if(best_w > PARITY_TOL && code->data_length_bits <= 256) {
                uint8_t* cols = (uint8_t*)malloc(kbits * parity_length);
                if(cols != NULL) {
                    for(size_t b = 0; b < kbits; b++) unit_parity(code, b, tmp, cols + b * parity_length);
                    uint8_t s1[64];
                    for(size_t a = 0; a < kbits && best_w > PARITY_TOL; a++) {
                        for(size_t k = 0; k < parity_length; k++) s1[k] = syn[k] ^ cols[a * parity_length + k];
                        for(size_t b = a + 1; b < kbits; b++) {
                            int w = weight(s1, cols + b * parity_length, parity_length);
                            if(w < best_w) { best_w = w; best_a = (long)a; best_b = (long)b; }
                            if(best_w <= PARITY_TOL) break;
                        }
                    }
                    free(cols);
                }
            }

            if(best_w <= PARITY_TOL && best_a >= 0) {
                buf[i + best_a / 8] ^= 0x80 >> (best_a % 8);
                cats_ldpc_corrected++;
                if(best_b >= 0) {
                    buf[i + best_b / 8] ^= 0x80 >> (best_b % 8);
                    cats_ldpc_corrected++;
                }
            }
            w0 = best_w;
        }
        cats_ldpc_parity_errors += w0;
        i += data_length;
    }

    return len;
}
