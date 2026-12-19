/* cats_rx.c - C wrapper around libCATS for the CATS receiver sketch (PE2BZ). */
#include "cats_rx.h"
#include "cats/packet.h"
#include "cats/whisker.h"
#include "cats/interleaver.h"
#include "cats/whitener.h"
#include "cats/ldpc.h"
#include "cats/error.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

extern int cats_ldpc_parity_errors;

static size_t add(char* out, size_t outlen, size_t pos, const char* fmt, ...);
#include <stdarg.h>
static size_t add(char* out, size_t outlen, size_t pos, const char* fmt, ...)
{
    if(pos >= outlen) return pos;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out + pos, outlen - pos, fmt, ap);
    va_end(ap);
    if(n < 0) return pos;
    pos += (size_t)n;
    return pos < outlen ? pos : outlen - 1;
}

int cats_rx_decode(uint8_t* buf, size_t len, char* out, size_t outlen, int* parity_errors,
                   size_t* semi_len)
{
    if(semi_len) *semi_len = 0;
    size_t pos = 0;
    out[0] = '\0';
    if(parity_errors) *parity_errors = -1;

    /* 1. deinterleave, 2. LDPC (systematic + parity check), 3. dewhiten */
    cats_deinterleave(buf, len);
    int dlen = (int)cats_ldpc_decode(buf, len);
    if(parity_errors) *parity_errors = cats_ldpc_parity_errors;
    if(dlen <= 2) {
        add(out, outlen, 0, "LDPC/length fail (%s)", cats_error_str);
        return 0;
    }
    cats_whiten(buf, dlen);

    /* 4. CRC + whiskers */
    cats_packet_t* pkt = NULL;
    if(cats_packet_prepare(&pkt) != CATS_SUCCESS) {
        add(out, outlen, 0, "out of memory");
        return 0;
    }
    if(cats_packet_semi_decode(pkt, buf, dlen) != CATS_SUCCESS) {
        add(out, outlen, 0, "CRC fail (%d parity bits wrong)", cats_ldpc_parity_errors);
        cats_packet_destroy(&pkt);
        return 0;
    }

    cats_whisker_t** w = NULL;
    int n = cats_packet_find_whiskers(pkt, WHISKER_TYPE_IDENTIFICATION, &w);
    if(n > 0 && w) {
        cats_whisker_t* id = w[0];
        int cl = id->len - 3;
        if(cl < 0) cl = 0;
        if(cl > 251) cl = 251;
        char call[252];
        memcpy(call, id->data.identification.callsign, cl);
        call[cl] = '\0';
        pos = add(out, outlen, pos, "%s-%u (icon %u)", call,
                  id->data.identification.ssid, id->data.identification.icon);
        free(w);
    } else {
        pos = add(out, outlen, pos, "(no callsign)");
    }

    cats_gps_whisker_t* gps = NULL;
    if(cats_packet_get_gps(pkt, &gps) == CATS_SUCCESS && gps) {
        pos = add(out, outlen, pos, "\n  GPS %.5f %.5f  alt %.0f m  spd %.1f m/s  hdg %u",
                  gps->latitude, gps->longitude, gps->altitude, gps->speed,
                  (unsigned)gps->heading);
    }

    char* comment = (char*)malloc(dlen + 1);
    if(comment) {
        if(cats_packet_get_comment(pkt, comment) == CATS_SUCCESS) {
            pos = add(out, outlen, pos, "\n  comment: %s", comment);
        }
        free(comment);
    }

    pos = add(out, outlen, pos, "\n  %d whiskers, %d bytes", pkt->numWhiskers, dlen - 2);
    cats_packet_destroy(&pkt);
    if(semi_len) *semi_len = (size_t)dlen;
    return 1;
}
