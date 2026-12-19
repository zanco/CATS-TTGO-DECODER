// felinet.cpp - minimal HTTP/2 + gRPC client for FELINET PushPackets (PE2BZ)
#include "felinet.h"

// ---------------------------------------------------------------- HTTP/2 helpers
static bool sendAll(Client& c, const uint8_t* p, size_t n) {
  size_t done = 0;
  uint32_t t = millis();
  while (done < n) {
    size_t w = c.write(p + done, n - done);
    if (w > 0) { done += w; t = millis(); }
    else if (millis() - t > 5000 || !c.connected()) return false;
    else delay(1);
  }
  return true;
}

static bool sendFrame(Client& c, uint8_t type, uint8_t flags, uint32_t stream,
                      const uint8_t* payload, size_t len) {
  uint8_t h[9] = {
    (uint8_t)(len >> 16), (uint8_t)(len >> 8), (uint8_t)len,
    type, flags,
    (uint8_t)((stream >> 24) & 0x7F), (uint8_t)(stream >> 16),
    (uint8_t)(stream >> 8), (uint8_t)stream
  };
  if (!sendAll(c, h, 9)) return false;
  return len == 0 || sendAll(c, payload, len);
}

static bool readAll(Client& c, uint8_t* p, size_t n, uint32_t timeoutMs) {
  size_t got = 0;
  uint32_t t = millis();
  while (got < n) {
    int a = c.available();
    if (a > 0) {
      int r = c.read(p + got, n - got);
      if (r > 0) { got += r; t = millis(); continue; }
    }
    if (millis() - t > timeoutMs) return false;
    if (!c.connected() && c.available() <= 0) return false;
    delay(1);
  }
  return true;
}

// HPACK: literal header field without indexing, name from static table index (4-bit prefix)
static size_t hpackIndexedName(uint8_t* out, uint8_t index, const char* value) {
  size_t n = 0;
  if (index < 15) out[n++] = index;
  else { out[n++] = 0x0F; out[n++] = index - 15; }
  size_t vl = strlen(value);            // values here are < 127 bytes, no Huffman
  out[n++] = (uint8_t)vl;
  memcpy(out + n, value, vl);
  return n + vl;
}

// HPACK: literal header field without indexing, new name
static size_t hpackNewName(uint8_t* out, const char* name, const char* value) {
  size_t n = 0;
  out[n++] = 0x00;
  size_t nl = strlen(name);
  out[n++] = (uint8_t)nl; memcpy(out + n, name, nl); n += nl;
  size_t vl = strlen(value);
  out[n++] = (uint8_t)vl; memcpy(out + n, value, vl); n += vl;
  return n;
}

static size_t varint(uint8_t* out, uint32_t v) {
  size_t n = 0;
  while (v >= 0x80) { out[n++] = (uint8_t)(v | 0x80); v >>= 7; }
  out[n++] = (uint8_t)v;
  return n;
}

// ---------------------------------------------------------------- PushPackets
bool felinet_push(Client& c, const char* authority,
                  const uint8_t* raw, size_t rawLen,
                  const uint8_t uuid[16], char* msg, size_t msgLen) {
  // connection preface + empty SETTINGS
  static const char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
  if (!sendAll(c, (const uint8_t*)preface, 24) || !sendFrame(c, 0x4, 0, 0, nullptr, 0)) {
    snprintf(msg, msgLen, "send preface failed");
    return false;
  }

  // HEADERS on stream 1
  uint8_t hb[256];
  size_t hl = 0;
  hb[hl++] = 0x83;                                        // :method POST
  hb[hl++] = 0x87;                                        // :scheme https
  hl += hpackIndexedName(hb + hl, 4, "/felinet.Handler/PushPackets");  // :path
  hl += hpackIndexedName(hb + hl, 1, authority);          // :authority
  hl += hpackIndexedName(hb + hl, 31, "application/grpc");// content-type
  hl += hpackNewName(hb + hl, "te", "trailers");
  hl += hpackIndexedName(hb + hl, 58, "cats-ttgo-pe2bz/0.1"); // user-agent
  if (!sendFrame(c, 0x1, 0x4, 1, hb, hl)) {               // END_HEADERS
    snprintf(msg, msgLen, "send headers failed");
    return false;
  }

  // DATA: gRPC message = 0x00 + 4-byte length + protobuf PacketIn
  size_t pbLen = 1 + 5 + rawLen + 1 + 1 + 16;             // upper bound with 5-byte varint
  uint8_t* d = (uint8_t*)malloc(5 + pbLen);
  if (!d) { snprintf(msg, msgLen, "out of memory"); return false; }
  size_t p = 5;
  d[p++] = 0x0A;                                          // field 1, bytes: raw
  p += varint(d + p, rawLen);
  memcpy(d + p, raw, rawLen); p += rawLen;
  d[p++] = 0x12;                                          // field 2, bytes: uuid
  d[p++] = 16;
  memcpy(d + p, uuid, 16); p += 16;
  uint32_t ml = p - 5;
  d[0] = 0; d[1] = ml >> 24; d[2] = ml >> 16; d[3] = ml >> 8; d[4] = ml;
  bool ok = sendFrame(c, 0x0, 0x1, 1, d, p);              // END_STREAM
  free(d);
  if (!ok) { snprintf(msg, msgLen, "send data failed"); return false; }

  // read frames until stream 1 ends, or an error
  bool got200 = false, ended = false, gotMsg = false;
  int grpcStatus = -1;
  uint32_t start = millis();
  while (!ended && millis() - start < 8000) {
    uint8_t h[9];
    if (!readAll(c, h, 9, 8000 - (millis() - start))) break;
    uint32_t len = ((uint32_t)h[0] << 16) | (h[1] << 8) | h[2];
    uint8_t type = h[3], flags = h[4];
    uint32_t sid = ((uint32_t)(h[5] & 0x7F) << 24) | (h[6] << 16) | (h[7] << 8) | h[8];
    if (len > 16384) { snprintf(msg, msgLen, "frame too large"); return false; }
    uint8_t* pl = (uint8_t*)malloc(len ? len : 1);
    if (!pl) { snprintf(msg, msgLen, "out of memory"); return false; }
    if (len && !readAll(c, pl, len, 5000)) { free(pl); break; }

    if (type == 0x4 && !(flags & 0x1)) {                  // SETTINGS -> ACK
      sendFrame(c, 0x4, 0x1, 0, nullptr, 0);
    } else if (type == 0x6 && !(flags & 0x1)) {           // PING -> ACK
      sendFrame(c, 0x6, 0x1, 0, pl, len);
    } else if (type == 0x7) {                             // GOAWAY
      uint32_t err = len >= 8 ? ((uint32_t)pl[4] << 24 | pl[5] << 16 | pl[6] << 8 | pl[7]) : 0;
      if (err != 0 || !got200) {
        snprintf(msg, msgLen, "GOAWAY error %u", (unsigned)err);
        free(pl);
        return false;
      }
    } else if (type == 0x3 && sid == 1) {                 // RST_STREAM
      uint32_t err = len >= 4 ? ((uint32_t)pl[0] << 24 | pl[1] << 16 | pl[2] << 8 | pl[3]) : 0;
      snprintf(msg, msgLen, "RST_STREAM error %u", (unsigned)err);
      free(pl);
      return false;
    } else if (type == 0x1 && sid == 1) {                 // HEADERS (response or trailers)
      size_t off = 0;
      if (flags & 0x8) off = 1 + pl[0];                   // PADDED
      if (flags & 0x20) off += 5;                         // PRIORITY
      if (!got200 && off < len && pl[off] == 0x88) got200 = true;   // :status 200 (static idx 8)
      // grpc-status: look for the plain literal "grpc-status" followed by its value
      for (size_t i = off; i + 12 < len; i++) {
        if (memcmp(pl + i, "grpc-status", 11) == 0) {
          uint8_t vl = pl[i + 11];
          if (vl >= 1 && vl < 4 && i + 12 + vl <= len) {
            grpcStatus = atoi(String((const char*)(pl + i + 12)).substring(0, vl).c_str());
          }
        }
      }
      if (flags & 0x1) ended = true;                      // END_STREAM
    } else if (type == 0x0 && sid == 1) {                 // DATA (response body)
      if (len >= 5) gotMsg = true;                        // the (empty) PushPacketResponse
      if (flags & 0x1) ended = true;
    }
    free(pl);
  }

  if (!got200) { snprintf(msg, msgLen, "no HTTP 200 from server"); return false; }
  if (!ended)  { snprintf(msg, msgLen, "no end of stream (timeout)"); return false; }
  if (grpcStatus > 0) { snprintf(msg, msgLen, "grpc-status %d", grpcStatus); return false; }
  // On success the server sends a response message (DATA) before the trailers.
  // An error is a "trailers-only" answer without DATA (its grpc-status is usually
  // Huffman-coded, which this small client does not decode).
  if (!gotMsg && grpcStatus != 0) { snprintf(msg, msgLen, "rejected by server (no response message)"); return false; }
  snprintf(msg, msgLen, "accepted");
  return true;
}
