CATS receiver for LilyGO T3 V1.6.1 (433 MHz SX1278) - PE2BZ, Nov 2026

1. Copy the folder "libCATS" to   Documents\Arduino\libraries\libCATS
   (so you get ...\libraries\libCATS\library.properties and ...\libCATS\src\...)
2. Copy the folder "CATS_RX_T3" to Documents\Arduino\CATS_RX_T3
3. Library Manager: install "Adafruit SSD1306" (and its "Adafruit GFX Library")
   or set USE_OLED to 0 in the sketch.
4. Board: ESP32 Dev Module (or TTGO LoRa32-OLED), upload, Serial Monitor 115200.
5. After setup no PC is needed: power (USB charger or LiPo) and antenna are enough.
   The sketch does not wait for the serial port; the OLED shows the status and
   packets are uploaded to FELINET over WiFi. The Serial Monitor is only for
   calibrating FREQ_OFFSET_HZ and for watching/reporting the decode details.

Settings at the top of CATS_RX_T3.ino:
  WIFI_SSID / WIFI_PASS  your WiFi network name and password
  FELINET_UPLOAD  1 = upload every decoded packet to FELINET, 0 = receive only
  CATS_FREQ_HZ    430500000
  FREQ_OFFSET_HZ  your TTGO crystal offset in Hz. Start with 0, receive a
                  transmitter that is known to be on frequency, and enter the
                  AFC value it prints (AFC +3356 Hz -> about 3365). Every board
                  is different; PE2BZ's board needed 3365.
  RXBW_REG        receive bandwidth (0x14 = 20.8 kHz)

libCATS changes for Arduino (original by Cam K. VE3KCN, BSD licence, see LICENSE.md):
  - ldpc.c: the Rust labrador-ldpc decoder is replaced by a parity check that also
    corrects 1-2 bit errors per LDPC block (less than a full LDPC decoder).
  - radio_iface.c (CBOR PC link) left out.
  - cats_rx.c/.h added: small C wrapper used by the sketch.

FELINET upload (CATS_RX_T3/felinet.cpp):
  - one HTTPS connection (TLS + HTTP/2) per packet to felinet.cats.radio:443,
    gRPC call felinet.Handler/PushPackets with PacketIn{raw, uuid}
  - runs in its own task on CPU core 0, so reception continues during an upload
  - a random UUID is made on first start and kept in flash
  - the TLS certificate is not checked (setInsecure) in this first version
  - tested 22 Nov 2026 against the real FELINET server: packets accepted and
    shown on amateur.sondehub.org (uploader shown there is the FELINET-SondeHub
    bridge VE9QLE-2, not your own call - FELINET carries no I-gate callsign)
  - "accepted" is also returned when FELINET drops your copy as a duplicate
    of the same packet from another I-gate

Bench test results (PE2BZ, 22 Nov 2026, RS41ng CATS transmitter, 110/146 byte packets):
  - clean decodes (0 parity errors) down to about -110 dBm as reported by the SX1278
  - clean decodes with the receiver tuned +9 kHz and -9 kHz off; AFC corrects it
  - RSSI is the SX1278's own reading; other chips (e.g. Si4463) can differ by
    several dB in absolute value

Reports welcome: please note the serial output lines ("sync ... RSSI ... AFC"
and "OK"/"FAIL") together with what other receivers heard at the same time.
