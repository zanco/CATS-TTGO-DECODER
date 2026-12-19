// felinet.h - minimal FELINET (CATS internet gateway) uploader for ESP32
// PE2BZ, November 2026
//
// FELINET speaks gRPC (HTTP/2). PushPackets is a client stream of
//   PacketIn { bytes raw = 1; bytes uuid = 2; }
// One stream carrying one message is sent per packet:
//   HTTP/2 POST /felinet.Handler/PushPackets, content-type application/grpc.
// "raw" is the CATS packet after dewhitening (whiskers + CRC), i.e. what
// cats_rx_decode() leaves in the buffer (semi-encoded packet).
#pragma once
#include <Arduino.h>
#include <Client.h>
#include <stdlib.h>

// Send one packet over an already connected client (TLS with ALPN "h2").
// Returns true when the server answered HTTP 200 and ended the stream without error.
// msg receives a short status text for the serial monitor.
bool felinet_push(Client& c, const char* authority,
                  const uint8_t* raw, size_t rawLen,
                  const uint8_t uuid[16], char* msg, size_t msgLen);
