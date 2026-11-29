#pragma once
// Minimal Improv Wi-Fi (serial transport) implementation.
// Spec: https://www.improv-wifi.com/serial/
// Bytes that aren't part of an Improv packet are handed back to the caller as plain text,
// so the same serial port can still be used for typing the pairing PIN.

#include <Arduino.h>
#include <functional>
#include <vector>

namespace improv {

enum : uint8_t { TYPE_CURRENT_STATE = 0x01, TYPE_ERROR_STATE = 0x02, TYPE_RPC = 0x03, TYPE_RPC_RESULT = 0x04 };
enum : uint8_t { STATE_AUTHORIZED = 0x02, STATE_PROVISIONING = 0x03, STATE_PROVISIONED = 0x04 };
enum : uint8_t { ERR_NONE = 0x00, ERR_INVALID_RPC = 0x01, ERR_UNKNOWN_RPC = 0x02, ERR_UNABLE_TO_CONNECT = 0x03, ERR_UNKNOWN = 0xFF };
enum : uint8_t { CMD_WIFI_SETTINGS = 0x01, CMD_GET_STATE = 0x02, CMD_GET_INFO = 0x03, CMD_GET_WIFI_NETWORKS = 0x04 };

struct Hooks {
  // Try to join the network; return true once connected. Called from the serial-polling task.
  std::function<bool(const String& ssid, const String& pass)> connect;
  std::function<bool()> isConnected;
  std::function<String()> url;  // redirect URL shown after provisioning
  std::function<void(const uint8_t*, size_t)> write;  // must write atomically w.r.t. other serial output
  const char* firmware = "";
  const char* version = "";
  const char* chip = "ESP32-C3";
  const char* deviceName = "";
};

class Transport {
 public:
  explicit Transport(Hooks h) : h_(std::move(h)) {}

  // Feed one byte. Non-Improv bytes are appended to `text`.
  void feed(uint8_t c, String& text) {
    static const char HDR[] = "IMPROV";
    buf_[len_++] = c;
    if (len_ <= 6) {
      if (c != (uint8_t)HDR[len_ - 1]) flushAsText(text);
      return;
    }
    if (len_ == 7 && c != 1) { flushAsText(text); return; }  // protocol version
    if (len_ < 9) return;
    size_t need = 9 + buf_[8] + 1;
    if (len_ < need) return;
    uint8_t sum = 0;
    for (size_t i = 0; i < need - 1; i++) sum += buf_[i];
    uint8_t type = buf_[7];
    std::vector<uint8_t> data(buf_ + 9, buf_ + 9 + buf_[8]);
    bool ok = sum == buf_[need - 1];
    len_ = 0;
    if (!ok) { sendError(ERR_INVALID_RPC); return; }
    if (type == TYPE_RPC) handleRpc(data);
  }

 private:
  void flushAsText(String& text) {
    // Emit everything except the last byte, then re-check the last byte as a possible header start.
    uint8_t last = buf_[len_ - 1];
    for (size_t i = 0; i + 1 < len_; i++) text += (char)buf_[i];
    len_ = 0;
    if (last == 'I') buf_[len_++] = last;
    else text += (char)last;
  }

  void send(uint8_t type, const std::vector<uint8_t>& data) {
    std::vector<uint8_t> p = {'I', 'M', 'P', 'R', 'O', 'V', 1, type, (uint8_t)data.size()};
    p.insert(p.end(), data.begin(), data.end());
    uint8_t sum = 0;
    for (uint8_t b : p) sum += b;
    p.push_back(sum);
    p.push_back('\n');
    h_.write(p.data(), p.size());
  }
  void sendState(uint8_t s) { send(TYPE_CURRENT_STATE, {s}); }
  void sendError(uint8_t e) { send(TYPE_ERROR_STATE, {e}); }
  void sendResult(uint8_t cmd, const std::vector<String>& strs) {
    std::vector<uint8_t> body;
    for (auto& s : strs) {
      body.push_back((uint8_t)s.length());
      body.insert(body.end(), s.begin(), s.end());
    }
    std::vector<uint8_t> d = {cmd, (uint8_t)body.size()};
    d.insert(d.end(), body.begin(), body.end());
    send(TYPE_RPC_RESULT, d);
  }

  void handleRpc(const std::vector<uint8_t>& d) {
    if (d.size() < 2 || d.size() < 2u + d[1]) { sendError(ERR_INVALID_RPC); return; }
    uint8_t cmd = d[0];
    const uint8_t* p = d.data() + 2;
    size_t n = d[1];
    switch (cmd) {
      case CMD_WIFI_SETTINGS: {
        if (n < 1 || n < 1u + p[0] + 1) { sendError(ERR_INVALID_RPC); return; }
        String ssid((const char*)p + 1, p[0]);
        size_t o = 1 + p[0];
        if (n < o + 1 + p[o]) { sendError(ERR_INVALID_RPC); return; }
        String pass((const char*)p + o + 1, p[o]);
        sendError(ERR_NONE);
        sendState(STATE_PROVISIONING);
        if (h_.connect(ssid, pass)) {
          sendState(STATE_PROVISIONED);
          sendResult(CMD_WIFI_SETTINGS, {h_.url()});
        } else {
          sendState(STATE_AUTHORIZED);
          sendError(ERR_UNABLE_TO_CONNECT);
        }
        break;
      }
      case CMD_GET_STATE:
        if (h_.isConnected()) {
          sendState(STATE_PROVISIONED);
          sendResult(CMD_GET_STATE, {h_.url()});
        } else {
          sendState(STATE_AUTHORIZED);
        }
        break;
      case CMD_GET_INFO:
        sendResult(CMD_GET_INFO, {h_.firmware, h_.version, h_.chip, h_.deviceName});
        break;
      case CMD_GET_WIFI_NETWORKS: {
        int count = WiFi.scanNetworks();
        for (int i = 0; i < count; i++) {
          if (WiFi.SSID(i).isEmpty()) continue;
          sendResult(CMD_GET_WIFI_NETWORKS,
                     {WiFi.SSID(i), String(WiFi.RSSI(i)), WiFi.encryptionType(i) == WIFI_AUTH_OPEN ? "NO" : "YES"});
        }
        WiFi.scanDelete();
        sendResult(CMD_GET_WIFI_NETWORKS, {});  // empty result = end of list
        break;
      }
      default:
        sendError(ERR_UNKNOWN_RPC);
    }
  }

  Hooks h_;
  uint8_t buf_[9 + 256 + 1];
  size_t len_ = 0;
};

}  // namespace improv
