extern "C" {
#include <fal.h>
}
#include "s06_ir.h"

#include "esphome/components/web_server_base/web_server_base.h"
#include "esphome/core/log.h"
#include "esphome/core/preferences.h"
#include <cstdlib>

#ifdef USE_ARDUINO
#include <ESPAsyncWebServer.h>
#endif

#include <algorithm>
#include <cctype>
#include <cstring>
#include <memory>

namespace esphome::s06_ir {

static const char *const TAG = "s06_ir";
static constexpr size_t MAX_CODES = 40;
static constexpr size_t MAX_TIMINGS = 512;
static constexpr size_t SMALL_MAX = 160;
static constexpr uint32_t PREF_KEY_BASE = 0x53360000;
static constexpr uint32_t PREF_KEY_BIG_OFF = 32;
static constexpr uint32_t PREF_KEY_MIGRATED = 77;
static constexpr uint32_t MIGRATED_MAGIC = 0x5336A5A5;
static constexpr uint32_t DAIKIN_PREF_KEY = 0x5336444B;        // "S6DK"
static constexpr uint32_t DAIKIN_TIMER_PREF_KEY = 0x53364454;  // "S6DT"
static constexpr int TACH_GPIO = 10;                           // RX1 via 1N4007 from CN_FAN_FB white
static constexpr char FW_VERSION[] = "2.2";
static constexpr size_t MAX_EVENTS = 40;
static constexpr uint8_t TACH_OFF_DEBOUNCE_S = 3;

#ifdef USE_ARDUINO
static volatile uint32_t g_tach_pulses = 0;
static void tach_isr() { g_tach_pulses++; }
#endif

struct CodeHdr {
  char magic[4];
  char name[33];
  char group[25];
  uint16_t freq;
  uint16_t count;
};
struct SmallSlot {
  CodeHdr h;
  int16_t timings[SMALL_MAX];
};
struct BigSlot {
  CodeHdr h;
  int16_t timings[MAX_TIMINGS];
};
static_assert(std::is_trivially_copyable<SmallSlot>::value, "SmallSlot must be trivially copyable");
static_assert(std::is_trivially_copyable<BigSlot>::value, "BigSlot must be trivially copyable");

static std::string sanitize_text(const std::string &in, size_t max_len) {
  std::string out;
  for (char c : in) {
    if (c == '"' || c == '\\' || c == '\n' || c == '\r' || c == '|')
      out.push_back(' ');
    else
      out.push_back(c);
    if (out.size() >= max_len)
      break;
  }
  while (!out.empty() && out.front() == ' ')
    out.erase(out.begin());
  while (!out.empty() && out.back() == ' ')
    out.pop_back();
  return out;
}

static std::string html_escape(const std::string &in) {
  std::string out;
  for (char c : in) {
    switch (c) {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      case '"': out += "&quot;"; break;
      default: out.push_back(c);
    }
  }
  return out;
}

static std::string json_escape(const std::string &in) {
  std::string out;
  for (char c : in) {
    if (c == '"' || c == '\\') {
      out.push_back('\\');
      out.push_back(c);
    } else if (static_cast<unsigned char>(c) < 0x20) {
      out.push_back(' ');
    } else {
      out.push_back(c);
    }
  }
  return out;
}

static std::string timings_csv(const std::vector<int32_t> &timings) {
  std::string out;
  for (size_t i = 0; i < timings.size(); i++) {
    if (i)
      out += ",";
    out += std::to_string(timings[i]);
  }
  return out;
}

static std::vector<int32_t> parse_timings_csv(const std::string &csv) {
  std::vector<int32_t> out;
  const char *s = csv.c_str();
  while (*s && out.size() < MAX_TIMINGS) {
    while (*s == ' ' || *s == ',')
      s++;
    if (!*s)
      break;
    char *end = nullptr;
    long v = std::strtol(s, &end, 10);
    if (end == s)
      break;
    out.push_back(static_cast<int32_t>(v));
    s = end;
  }
  return out;
}

static bool parse_json_string(const std::string &json, size_t quote_pos, std::string &value, size_t &end_pos) {
  if (quote_pos >= json.size() || json[quote_pos] != '"')
    return false;
  value.clear();
  size_t i = quote_pos + 1;
  while (i < json.size()) {
    char c = json[i];
    if (c == '\\' && i + 1 < json.size()) {
      i++;
      char n = json[i];
      if (n == 'n')
        value.push_back(' ');
      else if (n == 't')
        value.push_back(' ');
      else
        value.push_back(n);
      i++;
    } else if (c == '"') {
      end_pos = i + 1;
      return true;
    } else {
      value.push_back(c);
      i++;
    }
  }
  return false;
}

static bool find_json_string_field(const std::string &json, const std::string &key, size_t from, std::string &value,
                                   size_t &after) {
  std::string pat = "\"" + key + "\"";
  size_t p = json.find(pat, from);
  if (p == std::string::npos)
    return false;
  size_t colon = json.find(':', p + pat.size());
  if (colon == std::string::npos)
    return false;
  size_t q = json.find('"', colon);
  if (q == std::string::npos)
    return false;
  return parse_json_string(json, q, value, after);
}

static bool find_json_int_field(const std::string &json, const std::string &key, size_t from, long &value,
                                size_t &after) {
  std::string pat = "\"" + key + "\"";
  size_t p = json.find(pat, from);
  if (p == std::string::npos)
    return false;
  size_t colon = json.find(':', p + pat.size());
  if (colon == std::string::npos)
    return false;
  const char *s = json.c_str() + colon + 1;
  char *end = nullptr;
  value = std::strtol(s, &end, 10);
  after = static_cast<size_t>(end - json.c_str());
  return end != s;
}

void S06IRComponent::log_event(const std::string &msg) {
  uint32_t up = millis() / 1000UL;
  uint32_t h = up / 3600UL;
  uint32_t m = (up % 3600UL) / 60UL;
  uint32_t s = up % 60UL;
  char prefix[24];
  std::snprintf(prefix, sizeof(prefix), "[%02u:%02u:%02u] ", h, m, s);
  this->events_.push_back(std::string(prefix) + sanitize_text(msg, 120));
  if (this->events_.size() > MAX_EVENTS)
    this->events_.erase(this->events_.begin());
}

std::string S06IRComponent::events_json() const {
  std::string out = "[";
  for (size_t i = 0; i < this->events_.size(); i++) {
    if (i)
      out += ",";
    out += "\"" + json_escape(this->events_[i]) + "\"";
  }
  out += "]";
  return out;
}

void S06IRComponent::loop() {
  uint32_t now = millis();
#ifdef USE_ARDUINO
  if (now - this->tach_window_ms_ >= 1000) {
    uint32_t elapsed = now - this->tach_window_ms_;
    uint32_t total = g_tach_pulses;
    uint32_t pulses = total - this->tach_last_count_;
    this->tach_last_count_ = total;
    this->tach_window_ms_ = now;
    this->fan_hz_ = (elapsed > 0) ? static_cast<uint32_t>((pulses * 1000UL) / elapsed) : 0;
    if (pulses >= 2) {
      this->tach_off_streak_ = 0;
      if (!this->fan_running_) {
        this->fan_running_ = true;
        this->daikin_.power = 1;
        this->log_event("Ventola ACCESA (" + std::to_string(this->fan_hz_) + " Hz) -> LCD ON");
        ESP_LOGI(TAG, "Feedback ventola (GPIO%d): ACCESA (%u Hz) -> display ON", TACH_GPIO, this->fan_hz_);
      }
    } else if (this->fan_running_) {
      if (this->tach_off_streak_ < 255)
        this->tach_off_streak_++;
      if (this->tach_off_streak_ >= TACH_OFF_DEBOUNCE_S) {
        this->fan_running_ = false;
        this->daikin_.power = 0;
        this->log_event("Ventola SPENTA (confermato dopo " + std::to_string(TACH_OFF_DEBOUNCE_S) + "s) -> LCD OFF");
        ESP_LOGI(TAG, "Feedback ventola (GPIO%d): SPENTA (debounce %us) -> display OFF", TACH_GPIO,
                 TACH_OFF_DEBOUNCE_S);
      }
    }
  }
#endif
  if (!this->capturing_)
    return;
  if (this->captured_) {
    if (now - this->last_frame_ms_ > 900) {
      this->capturing_ = false;
      ESP_LOGI(TAG, "Cattura IR completata: %zu tempi", this->candidate_.size());
    }
  } else if (static_cast<int32_t>(now - this->capture_deadline_) > 0) {
    this->capturing_ = false;
    ESP_LOGW(TAG, "Timeout cattura IR");
  }
}

void S06IRComponent::dump_config() {
  ESP_LOGCONFIG(TAG, "S06 IR Library: %zu codici salvati", this->codes_.size());
}

bool S06IRComponent::on_receive(remote_base::RemoteReceiveData data) {
  if (!this->capturing_)
    return false;
  const auto &raw = data.get_raw_data();
  if (raw.empty())
    return false;
  uint32_t now = millis();
  if (this->candidate_.empty()) {
    this->candidate_ = raw;
  } else {
    int32_t gap = static_cast<int32_t>((now - this->last_frame_ms_) * 1000);
    if (gap < 1000)
      gap = 1000;
    if (gap > 200000)
      gap = 200000;
    this->candidate_.push_back(-gap);
    this->candidate_.insert(this->candidate_.end(), raw.begin(), raw.end());
  }
  if (this->candidate_.size() > MAX_TIMINGS)
    this->candidate_.resize(MAX_TIMINGS);
  this->captured_ = true;
  this->last_frame_ms_ = now;
  return false;
}

void S06IRComponent::start_capture() {
  this->candidate_.clear();
  this->captured_ = false;
  this->capturing_ = true;
  this->capture_deadline_ = millis() + 20000;
  this->last_frame_ms_ = millis();
  ESP_LOGI(TAG, "Avvio cattura IR (20s): punta il telecomando verso il ricevitore");
}

void S06IRComponent::clear_candidate() {
  this->candidate_.clear();
  this->captured_ = false;
  this->capturing_ = false;
}

static std::vector<int32_t> normalize_timings(std::vector<int32_t> t) {
  // Drop leading garbage (e.g. a huge idle gap captured before the real frame).
  for (int guard = 0; guard < 4 && t.size() >= 2; guard++) {
    int64_t second = t[1];
    if (second < 0)
      second = -second;
    if (second > 1000000) {
      t.erase(t.begin(), t.begin() + 2);
      continue;
    }
    if (t[0] < 0) {
      t.erase(t.begin());
      continue;
    }
    break;
  }
  for (auto &v : t) {
    if (v > 200000)
      v = 200000;
    if (v < -200000)
      v = -200000;
  }
  return t;
}

static int16_t clamp_timing(int32_t v) {
  if (v > 32767)
    return 32767;
  if (v < -32767)
    return -32767;
  return static_cast<int16_t>(v);
}

static bool decode_code(const CodeHdr &h, const int16_t *timings, IrCode &code) {
  if (std::memcmp(h.magic, "S06C", 4) != 0)
    return false;
  if (h.count == 0 || h.count > MAX_TIMINGS)
    return false;
  code.name = sanitize_text(std::string(h.name, strnlen(h.name, sizeof(h.name))), 32);
  code.group = sanitize_text(std::string(h.group, strnlen(h.group, sizeof(h.group))), 24);
  if (code.name.empty())
    code.name = "Codice";
  if (code.group.empty())
    code.group = "Generale";
  code.freq = h.freq ? h.freq : 38000;
  code.timings.clear();
  for (uint16_t t = 0; t < h.count; t++)
    code.timings.push_back(timings[t]);
  return true;
}

// ===================== Library storage: raw FAL partition "userdata" =====================
// Two banks (A/B) of 16 KiB each, sequence-numbered + CRC32 for power-fail safety.
// The partition is 0x25000 (148 KiB) and unused by ESPHome, so the library has huge headroom.

static constexpr uint32_t LIB_MAGIC = 0x5330364C;  // "S06L"
static constexpr uint32_t LIB_BANK_SIZE = 0x4000;  // 16 KiB bank (4 flash sectors)
static constexpr uint32_t LIB_LEGACY_BANK_SIZE = 0x8000;  // first layout, kept for migration only
static constexpr uint32_t LIB_HDR_SIZE = 20;
static constexpr uint32_t LIB_MAX_PAYLOAD = LIB_BANK_SIZE - LIB_HDR_SIZE;

struct LibBankHdr {
  uint32_t magic;
  uint32_t seq;
  uint16_t version;
  uint16_t count;
  uint32_t payload_len;
  uint32_t crc32;
};
static_assert(std::is_trivially_copyable<LibBankHdr>::value, "LibBankHdr must be trivially copyable");

static uint32_t lib_crc32(const uint8_t *data, size_t len) {
  uint32_t crc = 0xFFFFFFFFu;
  for (size_t i = 0; i < len; i++) {
    crc ^= data[i];
    for (int b = 0; b < 8; b++)
      crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
  }
  return crc ^ 0xFFFFFFFFu;
}

static void put_u16(std::vector<uint8_t> &out, uint16_t v) {
  out.push_back(static_cast<uint8_t>(v & 0xFF));
  out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
}

static uint16_t get_u16(const uint8_t *p) {
  return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

static const struct fal_partition *lib_partition() {
  static const struct fal_partition *part = nullptr;
  if (part == nullptr) {
    fal_init();
    part = fal_partition_find("userdata");
  }
  return part;
}

static std::vector<uint8_t> lib_serialize(const std::vector<IrCode> &codes) {
  std::vector<uint8_t> p;
  for (const auto &code : codes) {
    size_t n = std::min<size_t>(code.timings.size(), MAX_TIMINGS);
    if (n == 0 || n > MAX_TIMINGS)
      continue;
    uint8_t nlen = static_cast<uint8_t>(std::min<size_t>(code.name.size(), 32));
    uint8_t glen = static_cast<uint8_t>(std::min<size_t>(code.group.size(), 24));
    p.push_back(nlen);
    p.push_back(glen);
    put_u16(p, static_cast<uint16_t>(code.freq > 65535 ? 38000 : code.freq));
    put_u16(p, static_cast<uint16_t>(n));
    p.insert(p.end(), code.name.begin(), code.name.begin() + nlen);
    p.insert(p.end(), code.group.begin(), code.group.begin() + glen);
    for (size_t t = 0; t < n; t++) {
      int16_t v = clamp_timing(code.timings[t]);
      put_u16(p, static_cast<uint16_t>(v));
    }
  }
  return p;
}

static bool lib_parse(const uint8_t *data, size_t len, std::vector<IrCode> &out) {
  out.clear();
  size_t pos = 0;
  while (pos + 6 <= len && out.size() < MAX_CODES) {
    size_t nlen = data[pos], glen = data[pos + 1];
    uint16_t freq = get_u16(data + pos + 2);
    uint16_t count = get_u16(data + pos + 4);
    pos += 6;
    if (nlen > 40 || glen > 32 || count == 0 || count > MAX_TIMINGS)
      return false;
    if (pos + nlen + glen + 2 * count > len)
      return false;
    IrCode code;
    code.name = sanitize_text(std::string(reinterpret_cast<const char *>(data + pos), nlen), 32);
    pos += nlen;
    code.group = sanitize_text(std::string(reinterpret_cast<const char *>(data + pos), glen), 24);
    pos += glen;
    if (code.name.empty())
      code.name = "Codice";
    if (code.group.empty())
      code.group = "Generale";
    code.freq = freq ? freq : 38000;
    code.timings.reserve(count);
    for (size_t t = 0; t < count; t++) {
      int16_t v = static_cast<int16_t>(get_u16(data + pos));
      pos += 2;
      code.timings.push_back(v);
    }
    out.push_back(std::move(code));
  }
  return true;
}

bool S06IRComponent::library_load_() {
  const struct fal_partition *part = lib_partition();
  if (part == nullptr)
    return false;
  // Offsets to probe: new layout banks (0, 0x4000) + first-layout bank B (0x8000, 32 KiB payload).
  struct Probe {
    uint32_t offset;
    uint32_t cap;
  };
  const Probe probes[3] = {{0, LIB_BANK_SIZE}, {LIB_BANK_SIZE, LIB_BANK_SIZE}, {LIB_LEGACY_BANK_SIZE, LIB_LEGACY_BANK_SIZE}};
  int best_probe = -1;
  uint32_t best_seq = 0;
  std::vector<IrCode> best_codes;
  std::vector<uint8_t> buf;
  for (int i = 0; i < 3; i++) {
    LibBankHdr hdr{};
    if (fal_partition_read(part, probes[i].offset, reinterpret_cast<uint8_t *>(&hdr), sizeof(hdr)) < 0)
      continue;
    if (hdr.magic != LIB_MAGIC || hdr.version != 1 || hdr.payload_len > probes[i].cap - LIB_HDR_SIZE)
      continue;
    buf.resize(hdr.payload_len);
    if (fal_partition_read(part, probes[i].offset + LIB_HDR_SIZE, buf.data(), hdr.payload_len) < 0)
      continue;
    if (lib_crc32(buf.data(), buf.size()) != hdr.crc32)
      continue;
    if (best_probe >= 0 && hdr.seq <= best_seq)
      continue;
    std::vector<IrCode> parsed;
    if (!lib_parse(buf.data(), buf.size(), parsed))
      continue;
    best_probe = i;
    best_seq = hdr.seq;
    best_codes = std::move(parsed);
  }
  if (best_probe < 0)
    return false;
  uint32_t off = probes[best_probe].offset;
  this->lib_bank_offset_ = off;
  this->lib_legacy_ = (off == LIB_LEGACY_BANK_SIZE);
  this->lib_seq_ = best_seq;
  this->codes_ = std::move(best_codes);
  ESP_LOGI(TAG, "Libreria caricata da offset 0x%" PRIX32 " (seq %" PRIu32 "): %zu codici", off, best_seq,
           this->codes_.size());
  return true;
}

bool S06IRComponent::library_save_() {
  const struct fal_partition *part = lib_partition();
  if (part == nullptr) {
    ESP_LOGE(TAG, "Partizione 'userdata' non trovata: salvataggio fallito");
    return false;
  }
  std::vector<uint8_t> payload = lib_serialize(this->codes_);
  if (payload.size() > LIB_MAX_PAYLOAD) {
    ESP_LOGE(TAG, "Libreria troppo grande (%zu byte): salvataggio annullato", payload.size());
    return false;
  }
  uint32_t target = (this->lib_bank_offset_ == 0) ? LIB_BANK_SIZE : 0;
  uint32_t seq = this->lib_seq_ + 1;
  LibBankHdr hdr{};
  hdr.magic = LIB_MAGIC;
  hdr.seq = seq;
  hdr.version = 1;
  hdr.count = static_cast<uint16_t>(this->codes_.size());
  hdr.payload_len = static_cast<uint32_t>(payload.size());
  hdr.crc32 = lib_crc32(payload.data(), payload.size());

  // Erase only the flash sectors actually needed (1 sector is enough for a typical library).
  size_t total = LIB_HDR_SIZE + payload.size();
  size_t padded = (total + 3u) & ~3u;
  uint32_t erase_len = static_cast<uint32_t>(((padded + 4095u) / 4096u) * 4096u);
  if (erase_len > LIB_BANK_SIZE)
    erase_len = LIB_BANK_SIZE;
  lt_wdt_feed();
  if (fal_partition_erase(part, target, erase_len) < 0) {
    ESP_LOGE(TAG, "Erase offset 0x%" PRIX32 " fallito", target);
    return false;
  }
  lt_wdt_feed();
  // If we just migrated away from the old 32 KiB layout, wipe the stale 0x4000..0x8000 region once.
  if (this->lib_legacy_) {
    fal_partition_erase(part, LIB_BANK_SIZE, LIB_BANK_SIZE);
    this->lib_legacy_ = false;
  }
  std::vector<uint8_t> image(padded, 0);
  std::memcpy(image.data(), &hdr, LIB_HDR_SIZE);
  if (!payload.empty())
    std::memcpy(image.data() + LIB_HDR_SIZE, payload.data(), payload.size());
  lt_wdt_feed();
  int rc = fal_partition_write(part, target, image.data(), image.size());
  lt_wdt_feed();
  if (rc < 0) {
    ESP_LOGE(TAG, "Scrittura offset 0x%" PRIX32 " fallita", target);
    return false;
  }
  LibBankHdr check{};
  if (fal_partition_read(part, target, reinterpret_cast<uint8_t *>(&check), sizeof(check)) < 0 ||
      check.magic != LIB_MAGIC || check.seq != seq || check.crc32 != hdr.crc32 || check.payload_len != hdr.payload_len) {
    ESP_LOGE(TAG, "Verifica scrittura offset 0x%" PRIX32 " fallita", target);
    return false;
  }
  this->lib_bank_offset_ = target;
  this->lib_seq_ = seq;
  ESP_LOGI(TAG, "Libreria salvata su offset 0x%" PRIX32 " (seq %" PRIu32 "): %zu codici, %zu byte (%" PRIu32 " settore/i)", target, seq, this->codes_.size(), payload.size(), erase_len / 4096u);
  return true;
}

// One-time import of codes from the old FlashDB (KVS) layout used by earlier firmware builds.
size_t S06IRComponent::library_migrate_kvs_() {
  if (global_preferences == nullptr)
    return 0;
  std::vector<IrCode> found;
  for (size_t i = 0; i < MAX_CODES; i++) {
    IrCode code;
    SmallSlot ss{};
    auto pref = global_preferences->make_preference<SmallSlot>(PREF_KEY_BASE + static_cast<uint32_t>(i));
    if (pref.load(&ss) && decode_code(ss.h, ss.timings, code)) {
      found.push_back(std::move(code));
      continue;
    }
    BigSlot bs{};
    auto pref_big =
        global_preferences->make_preference<BigSlot>(PREF_KEY_BASE + PREF_KEY_BIG_OFF + static_cast<uint32_t>(i));
    if (pref_big.load(&bs) && decode_code(bs.h, bs.timings, code)) {
      found.push_back(std::move(code));
    }
  }
  if (found.empty())
    return 0;
  this->codes_ = std::move(found);
  if (!this->library_save_()) {
    return 0;
  }
  return this->codes_.size();
}

void S06IRComponent::load_codes() {
  this->codes_.clear();
  if (this->library_load_())
    return;
  size_t migrated = this->library_migrate_kvs_();
  if (migrated > 0)
    ESP_LOGI(TAG, "Migrazione da FlashDB: %zu codici importati nella nuova libreria", migrated);
}

bool S06IRComponent::save_candidate(const std::string &name, const std::string &group, uint32_t freq) {
  if (this->candidate_.empty())
    return false;
  IrCode code;
  code.name = sanitize_text(name, 32);
  if (code.name.empty())
    code.name = "Codice";
  code.group = sanitize_text(group, 24);
  if (code.group.empty())
    code.group = "Generale";
  code.freq = freq ? freq : 38000;
  code.timings = this->candidate_;
  return this->save_code(code);
}

bool S06IRComponent::save_code(const IrCode &code_in) {
  IrCode code = code_in;
  code.timings = normalize_timings(code.timings);
  if (code.timings.empty() || code.timings.size() > MAX_TIMINGS || this->codes_.size() >= MAX_CODES)
    return false;
  this->codes_.push_back(code);
  if (!this->library_save_()) {
    this->codes_.pop_back();
    return false;
  }
  return true;
}

bool S06IRComponent::send_timings(const std::vector<int32_t> &timings, uint32_t freq) {
  if (this->transmitter_ == nullptr || timings.empty())
    return false;
  auto call = this->transmitter_->transmit();
  auto *data = call.get_data();
  data->set_carrier_frequency(freq ? freq : 38000);
  data->set_data(timings);
  call.perform();
  return true;
}

bool S06IRComponent::send_code(size_t index) {
  if (index >= this->codes_.size())
    return false;
  const auto &code = this->codes_[index];
  ESP_LOGI(TAG, "Invio IR: %s / %s (%u Hz, %zu tempi)", code.group.c_str(), code.name.c_str(), code.freq,
           code.timings.size());
  return this->send_timings(code.timings, code.freq);
}

bool S06IRComponent::send_code_repeat(size_t index, uint32_t repeats) {
  if (index >= this->codes_.size())
    return false;
  if (repeats == 0)
    repeats = 1;
  if (repeats > 10)
    repeats = 10;
  for (uint32_t i = 0; i < repeats; i++) {
    this->set_timeout(i * 300, [this, index]() { this->send_code(index); });
  }
  return true;
}

bool S06IRComponent::update_code(size_t index, const std::string &name, const std::string &group, uint32_t freq) {
  if (index >= this->codes_.size())
    return false;
  auto &code = this->codes_[index];
  std::string n = sanitize_text(name, 32);
  if (!n.empty())
    code.name = n;
  std::string g = sanitize_text(group, 24);
  if (!g.empty())
    code.group = g;
  if (freq)
    code.freq = freq;
  code.timings = normalize_timings(code.timings);
  return this->library_save_();
}

bool S06IRComponent::delete_code(size_t index) {
  if (index >= this->codes_.size())
    return false;
  this->codes_.erase(this->codes_.begin() + static_cast<int32_t>(index));
  return this->library_save_();
}

std::string S06IRComponent::export_json() const {
  std::string out = "[\n";
  for (size_t i = 0; i < this->codes_.size(); i++) {
    const auto &code = this->codes_[i];
    if (i)
      out += ",\n";
    out += "{\"name\":\"" + json_escape(code.name) + "\",\"group\":\"" + json_escape(code.group) +
           "\",\"freq\":" + std::to_string(code.freq) + ",\"timings\":[";
    for (size_t t = 0; t < code.timings.size(); t++) {
      if (t)
        out += ",";
      out += std::to_string(code.timings[t]);
    }
    out += "]}";
  }
  out += "\n]\n";
  return out;
}

size_t S06IRComponent::import_json(const std::string &json) {
  size_t added = 0;
  size_t pos = 0;
  while (this->codes_.size() < MAX_CODES) {
    std::string name, group;
    size_t after = pos;
    if (!find_json_string_field(json, "name", pos, name, after))
      break;
    size_t next = after;
    find_json_string_field(json, "group", after, group, next);
    long freq = 38000;
    find_json_int_field(json, "freq", after, freq, next);
    size_t tpos = json.find("\"timings\"", after);
    if (tpos == std::string::npos)
      break;
    size_t open = json.find('[', tpos);
    size_t close = json.find(']', open);
    if (open == std::string::npos || close == std::string::npos)
      break;
    std::string inside = json.substr(open + 1, close - open - 1);
    auto timings = parse_timings_csv(inside);
    if (!timings.empty()) {
      IrCode code;
      code.name = sanitize_text(name, 32);
      if (code.name.empty())
        code.name = "Codice";
      code.group = sanitize_text(group, 24);
      if (code.group.empty())
        code.group = "Generale";
      code.freq = freq > 0 ? static_cast<uint32_t>(freq) : 38000;
      code.timings = timings;
      this->codes_.push_back(std::move(code));
      added++;
    }
    pos = close + 1;
  }
  if (added && !this->library_save_())
    return 0;
  return added;
}

// ===================== Daikin WRC-HPC / HPGS02 64-bit protocol =====================
// Verified 8-byte LSB-first frame at 38 kHz:
//   Preamble: 9900,-9850, 9900,-9850   Header: 4680,-2500
//   Bit 0: 375,-350   Bit 1: 375,-940   Trailer: 375,-10000
//   r[0] = 0x16 (fixed header)
//   r[1] = (fan_or_special << 4) | mode
//          mode: 0x2=Cool, 0x1=Dry, 0x4=Fan, 0x8=Heat
//          fan : 0x1=Auto, 0x8=Low(1), 0x4=Med(2), 0x2=High(3), 0x3=Turbo, 0x9=Quiet
//   r[2] = clock minute (BCD, 0x00..0x59)
//   r[3] = clock hour (BCD, 0x00..0x23)
//   r[4] = Timer ON:  (enabled << 7) | (half_hour << 6) | to_bcd(hour)
//   r[5] = Timer OFF: (enabled << 7) | (half_hour << 6) | to_bcd(hour)
//   r[6] = temperature in BCD (0x16..0x30)
//   r[7] = (checksum4 << 4) | flags
//          flags: bit0=Swing, bit1=Sleep, bit2=1(base), bit3=PowerToggleEvent
//          checksum4 = sum(other 15 nibbles) & 0x0F

static inline uint8_t to_bcd(uint8_t v) { return static_cast<uint8_t>(((v / 10) << 4) | (v % 10)); }

static std::string lower_copy(const std::string &s) {
  std::string out = s;
  std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

void S06IRComponent::daikin_load_state_() {
  if (global_preferences == nullptr)
    return;
  DaikinState st{};
  auto pref = global_preferences->make_preference<DaikinState>(DAIKIN_PREF_KEY);
  if (pref.load(&st)) {
    if (st.mode > 3)
      st.mode = 0;
    if (st.fan > 3)
      st.fan = 0;
    if (st.temp < 16 || st.temp > 30)
      st.temp = 23;
    st.power = st.power ? 1 : 0;
    st.swing = st.swing ? 1 : 0;
    st.turbo = st.turbo ? 1 : 0;
    st.quiet = st.quiet ? 1 : 0;
    if (st.turbo && st.quiet)
      st.quiet = 0;
    st.sleep = st.sleep ? 1 : 0;
    this->daikin_ = st;
    ESP_LOGI(TAG, "Stato Daikin ripristinato: power=%u mode=%u fan=%u temp=%u swing=%u turbo=%u quiet=%u sleep=%u",
             st.power, st.mode, st.fan, st.temp, st.swing, st.turbo, st.quiet, st.sleep);
  }
  DaikinTimerState ts{};
  auto tpref = global_preferences->make_preference<DaikinTimerState>(DAIKIN_TIMER_PREF_KEY);
  if (tpref.load(&ts)) {
    ts.on_en = ts.on_en ? 1 : 0;
    ts.on_h = ts.on_h <= 23 ? ts.on_h : 0;
    ts.on_m30 = ts.on_m30 ? 1 : 0;
    ts.off_en = ts.off_en ? 1 : 0;
    ts.off_h = ts.off_h <= 23 ? ts.off_h : 22;
    ts.off_m30 = ts.off_m30 ? 1 : 0;
    this->daikin_timer_ = ts;
  }
}

void S06IRComponent::daikin_save_state_() {
  if (global_preferences == nullptr)
    return;
  auto pref = global_preferences->make_preference<DaikinState>(DAIKIN_PREF_KEY);
  pref.save(&this->daikin_);
  auto tpref = global_preferences->make_preference<DaikinTimerState>(DAIKIN_TIMER_PREF_KEY);
  tpref.save(&this->daikin_timer_);
  global_preferences->sync();
}

void S06IRComponent::daikin_sync_clock(int hour, int minute) {
  if (hour >= 0 && hour <= 23 && minute >= 0 && minute <= 59) {
    this->daikin_clock_h_ = static_cast<uint8_t>(hour);
    this->daikin_clock_m_ = static_cast<uint8_t>(minute);
    this->daikin_clock_ms_ = millis();
  }
}

std::array<uint8_t, 8> S06IRComponent::daikin_encode_frame(bool power_toggle) const {
  std::array<uint8_t, 8> r{};
  static constexpr uint8_t MODE_MAP[4] = {0x2, 0x1, 0x4, 0x8};  // Cool, Dry, Fan, Heat
  static constexpr uint8_t FAN_MAP[4] = {0x1, 0x8, 0x4, 0x2};   // Auto, Low, Med, High
  uint8_t mode_nib = MODE_MAP[this->daikin_.mode <= 3 ? this->daikin_.mode : 0];
  uint8_t fan_nib = FAN_MAP[this->daikin_.fan <= 3 ? this->daikin_.fan : 0];
  if (this->daikin_.turbo)
    fan_nib = 0x3;
  else if (this->daikin_.quiet)
    fan_nib = 0x9;

  uint8_t temp = this->daikin_.temp;
  if (temp < 16)
    temp = 16;
  if (temp > 30)
    temp = 30;

  uint32_t elapsed_min = (millis() - this->daikin_clock_ms_) / 60000UL;
  uint32_t total_min = static_cast<uint32_t>(this->daikin_clock_h_) * 60u + this->daikin_clock_m_ + elapsed_min;
  uint8_t cur_h = static_cast<uint8_t>((total_min / 60u) % 24u);
  uint8_t cur_m = static_cast<uint8_t>(total_min % 60u);

  r[0] = 0x16;
  r[1] = static_cast<uint8_t>((fan_nib << 4) | mode_nib);
  r[2] = to_bcd(cur_m);
  r[3] = to_bcd(cur_h);
  r[4] = static_cast<uint8_t>((this->daikin_timer_.on_en ? 0x80 : 0x00) |
                              (this->daikin_timer_.on_m30 ? 0x40 : 0x00) |
                              to_bcd(this->daikin_timer_.on_h <= 23 ? this->daikin_timer_.on_h : 0));
  r[5] = static_cast<uint8_t>((this->daikin_timer_.off_en ? 0x80 : 0x00) |
                              (this->daikin_timer_.off_m30 ? 0x40 : 0x00) |
                              to_bcd(this->daikin_timer_.off_h <= 23 ? this->daikin_timer_.off_h : 0));
  r[6] = to_bcd(temp);

  uint8_t flags = 0x4;
  if (this->daikin_.swing)
    flags |= 0x1;
  if (this->daikin_.sleep)
    flags |= 0x2;
  if (power_toggle)
    flags |= 0x8;

  uint32_t sum = 0;
  for (size_t i = 0; i < 7; i++) {
    sum += (r[i] >> 4) + (r[i] & 0x0F);
  }
  sum += flags;
  r[7] = static_cast<uint8_t>(((sum & 0x0F) << 4) | flags);
  return r;
}

bool S06IRComponent::daikin_send(bool power_toggle) {
  auto frame = this->daikin_encode_frame(power_toggle);
  std::vector<int32_t> timings;
  timings.reserve(136);
  // Preamble x2
  timings.push_back(9900);
  timings.push_back(-9850);
  timings.push_back(9900);
  timings.push_back(-9850);
  // Header
  timings.push_back(4680);
  timings.push_back(-2500);
  // 64 bits LSB-first per byte
  for (size_t i = 0; i < 8; i++) {
    uint8_t b = frame[i];
    for (int bit = 0; bit < 8; bit++) {
      timings.push_back(375);
      timings.push_back(((b >> bit) & 1) ? -940 : -350);
    }
  }
  // Trailer
  timings.push_back(375);
  timings.push_back(-10000);

  ESP_LOGI(TAG, "Daikin TX: %02X %02X %02X %02X %02X %02X %02X %02X (pwr_tgl=%d)", frame[0], frame[1], frame[2],
           frame[3], frame[4], frame[5], frame[6], frame[7], power_toggle ? 1 : 0);
  return this->send_timings(timings, 38000);
}

std::string S06IRComponent::daikin_state_json() const {
  static constexpr const char *MODE_NAMES[4] = {"cool", "dry", "fan", "heat"};
  static constexpr const char *FAN_NAMES[4] = {"auto", "low", "med", "high"};
  std::string out = "{\"power\":";
  out += this->daikin_.power ? "true" : "false";
  out += ",\"mode\":\"";
  out += MODE_NAMES[this->daikin_.mode <= 3 ? this->daikin_.mode : 0];
  out += "\",\"fan\":\"";
  out += FAN_NAMES[this->daikin_.fan <= 3 ? this->daikin_.fan : 0];
  out += "\",\"fan_idx\":" + std::to_string(this->daikin_.fan);
  out += ",\"mode_idx\":" + std::to_string(this->daikin_.mode);
  out += ",\"temp\":" + std::to_string(this->daikin_.temp);
  out += ",\"swing\":";
  out += this->daikin_.swing ? "true" : "false";
  out += ",\"turbo\":";
  out += this->daikin_.turbo ? "true" : "false";
  out += ",\"quiet\":";
  out += this->daikin_.quiet ? "true" : "false";
  out += ",\"sleep\":";
  out += this->daikin_.sleep ? "true" : "false";
  char tbuf[16];
  out += ",\"timer_on\":";
  out += this->daikin_timer_.on_en ? "true" : "false";
  std::snprintf(tbuf, sizeof(tbuf), "%02u:%s", this->daikin_timer_.on_h, this->daikin_timer_.on_m30 ? "30" : "00");
  out += ",\"timer_on_time\":\"";
  out += tbuf;
  out += "\",\"timer_off\":";
  out += this->daikin_timer_.off_en ? "true" : "false";
  std::snprintf(tbuf, sizeof(tbuf), "%02u:%s", this->daikin_timer_.off_h, this->daikin_timer_.off_m30 ? "30" : "00");
  out += ",\"timer_off_time\":\"";
  out += tbuf;
  out += "\"";
  auto f = this->daikin_encode_frame(false);
  char hex[32];
  std::snprintf(hex, sizeof(hex), "%02X %02X %02X %02X %02X %02X %02X %02X", f[0], f[1], f[2], f[3], f[4], f[5], f[6],
                f[7]);
  out += ",\"frame\":\"";
  out += hex;
  out += "\",\"fan_running\":";
  out += this->fan_running_ ? "true" : "false";
  out += ",\"fan_hz\":" + std::to_string(this->fan_hz_);
  out += "}";
  return out;
}

bool S06IRComponent::daikin_turn_on() {
  if (this->fan_running_) {
    this->daikin_.power = 1;
    this->log_event("Power ON saltato: clima già acceso (" + std::to_string(this->fan_hz_) + " Hz)");
    ESP_LOGI(TAG, "Daikin turn_on saltato: ventola già accesa");
    return true;
  }
  this->daikin_.power = 1;
  this->daikin_save_state_();
  this->log_event("Power ON inviato (anti-toggle)");
  return this->daikin_send(true);
}

bool S06IRComponent::daikin_turn_off() {
  if (!this->fan_running_) {
    this->daikin_.power = 0;
    this->log_event("Power OFF saltato: clima già spento");
    ESP_LOGI(TAG, "Daikin turn_off saltato: ventola già spenta");
    return true;
  }
  this->daikin_.power = 0;
  this->daikin_save_state_();
  this->log_event("Power OFF inviato (anti-toggle)");
  return this->daikin_send(true);
}

bool S06IRComponent::daikin_command(const std::string &cmd_in) {
  std::string cmd = lower_copy(cmd_in);
  bool power_toggle = false;
  if (cmd == "power_smart") {
    return this->fan_running_ ? this->daikin_turn_off() : this->daikin_turn_on();
  } else if (cmd == "turn_on" || cmd == "power_on") {
    return this->daikin_turn_on();
  } else if (cmd == "turn_off" || cmd == "power_off") {
    return this->daikin_turn_off();
  } else if (cmd == "power" || cmd == "power_force") {
    this->daikin_.power = this->daikin_.power ? 0 : 1;
    power_toggle = true;
    this->log_event(std::string("Power toggle forzato -> ") + (this->daikin_.power ? "ON" : "OFF"));
  } else if (cmd == "mode") {
    this->daikin_.mode = static_cast<uint8_t>((this->daikin_.mode + 1) % 4);
  } else if (cmd == "fan") {
    this->daikin_.turbo = 0;
    this->daikin_.quiet = 0;
    this->daikin_.fan = static_cast<uint8_t>((this->daikin_.fan + 1) % 4);
  } else if (cmd == "temp+" || cmd == "temp_up") {
    if (this->daikin_.temp < 30)
      this->daikin_.temp++;
  } else if (cmd == "temp-" || cmd == "temp_down") {
    if (this->daikin_.temp > 16)
      this->daikin_.temp--;
  } else if (cmd == "swing") {
    this->daikin_.swing = this->daikin_.swing ? 0 : 1;
  } else if (cmd == "turbo") {
    this->daikin_.turbo = this->daikin_.turbo ? 0 : 1;
    if (this->daikin_.turbo)
      this->daikin_.quiet = 0;
  } else if (cmd == "quiet") {
    this->daikin_.quiet = this->daikin_.quiet ? 0 : 1;
    if (this->daikin_.quiet)
      this->daikin_.turbo = 0;
  } else if (cmd == "sleep") {
    this->daikin_.sleep = this->daikin_.sleep ? 0 : 1;
  } else if (cmd == "timer_on") {
    if (!this->daikin_timer_.on_en) {
      this->daikin_timer_.on_en = 1;
    } else if (this->daikin_timer_.on_m30 == 0) {
      this->daikin_timer_.on_m30 = 1;
    } else {
      this->daikin_timer_.on_m30 = 0;
      this->daikin_timer_.on_h = static_cast<uint8_t>((this->daikin_timer_.on_h + 1) % 24);
    }
  } else if (cmd == "timer_off") {
    if (!this->daikin_timer_.off_en) {
      this->daikin_timer_.off_en = 1;
    } else if (this->daikin_timer_.off_m30 == 0) {
      this->daikin_timer_.off_m30 = 1;
    } else {
      this->daikin_timer_.off_m30 = 0;
      this->daikin_timer_.off_h = static_cast<uint8_t>((this->daikin_timer_.off_h + 1) % 24);
    }
  } else if (cmd == "timer_cancel" || cmd == "timer_cancel_on") {
    this->daikin_timer_.on_en = 0;
  } else if (cmd == "timer_cancel2" || cmd == "timer_cancel_off") {
    this->daikin_timer_.off_en = 0;
  } else if (cmd == "clock") {
    // Clock values are synced right before calling daikin_command()
  } else {
    ESP_LOGW(TAG, "Comando Daikin sconosciuto: %s", cmd_in.c_str());
    return false;
  }
  this->daikin_save_state_();
  if (!power_toggle)
    this->log_event("Daikin cmd: " + cmd + " (temp=" + std::to_string(this->daikin_.temp) + "C)");
  return this->daikin_send(power_toggle);
}

bool S06IRComponent::daikin_set(bool power, const std::string &mode, const std::string &fan, int temp, bool swing,
                                bool turbo, bool quiet, bool sleep) {
  bool power_toggle = (static_cast<uint8_t>(power ? 1 : 0) != this->daikin_.power);
  this->daikin_.power = power ? 1 : 0;
  std::string m = lower_copy(mode);
  if (m == "cool" || m == "freddo")
    this->daikin_.mode = 0;
  else if (m == "dry" || m == "deumidifica" || m == "deumidificatore")
    this->daikin_.mode = 1;
  else if (m == "fan" || m == "fan_only" || m == "ventola")
    this->daikin_.mode = 2;
  else if (m == "heat" || m == "caldo")
    this->daikin_.mode = 3;

  std::string f = lower_copy(fan);
  if (f == "auto")
    this->daikin_.fan = 0;
  else if (f == "low" || f == "1")
    this->daikin_.fan = 1;
  else if (f == "med" || f == "medium" || f == "2")
    this->daikin_.fan = 2;
  else if (f == "high" || f == "3")
    this->daikin_.fan = 3;

  if (temp >= 16 && temp <= 30)
    this->daikin_.temp = static_cast<uint8_t>(temp);
  this->daikin_.swing = swing ? 1 : 0;
  this->daikin_.turbo = turbo ? 1 : 0;
  this->daikin_.quiet = (quiet && !turbo) ? 1 : 0;
  this->daikin_.sleep = sleep ? 1 : 0;
  this->daikin_save_state_();
  this->log_event(std::string("Daikin set: pwr=") + (this->daikin_.power ? "1" : "0") +
                  " temp=" + std::to_string(this->daikin_.temp) + "C");
  return this->daikin_send(power_toggle);
}

// ------------------------- HTTP handler -------------------------

class IrRequestHandler : public AsyncWebHandler {
 public:
  explicit IrRequestHandler(S06IRComponent *parent) : parent_(parent) {}

  bool canHandle(AsyncWebServerRequest *request) const override {
#ifdef USE_ARDUINO
    String url = request->url();
    return url == "/ir" || url == "/daikin" || url.startsWith("/daikin/") || url.startsWith("/ir/");
#else
    return false;
#endif
  }

  bool isRequestHandlerTrivial() const override { return false; }

  void handleRequest(AsyncWebServerRequest *request) override {
#ifdef USE_ARDUINO
    String url_s = request->url();
    std::string url = url_s.c_str();
    bool is_post = request->method() == HTTP_POST;

    auto arg = [&](const char *name) -> std::string {
      String v = request->arg(name);
      return std::string(v.c_str());
    };
    auto send_html = [&](std::string html) {
      auto shared = std::make_shared<std::string>(std::move(html));
      auto *resp = request->beginResponse(
          "text/html; charset=utf-8", shared->size(),
          [shared](uint8_t *buffer, size_t maxLen, size_t index) -> size_t {
            if (index >= shared->size())
              return 0;
            size_t n = std::min(maxLen, shared->size() - index);
            std::memcpy(buffer, shared->data() + index, n);
            return n;
          });
      request->send(resp);
    };
    auto redirect_ir = [&](const char *msg = "") {
      if (msg && *msg)
        request->redirect(String("/ir?msg=") + msg);
      else
        request->redirect("/ir");
    };

    if (url == "/daikin") {
      send_html(this->render_daikin());
      return;
    }
    if (url == "/daikin/state") {
      request->send(200, "application/json", String(this->parent_->daikin_state_json().c_str()));
      return;
    }
    if (url == "/daikin/cmd") {
      if (!is_post) {
        request->send(405, "text/plain", "Metodo non consentito");
        return;
      }
      std::string cmd = arg("cmd");
      std::string ch = arg("ch");
      std::string cm = arg("cm");
      if (!ch.empty() && !cm.empty()) {
        this->parent_->daikin_sync_clock(static_cast<int>(std::strtol(ch.c_str(), nullptr, 10)),
                                         static_cast<int>(std::strtol(cm.c_str(), nullptr, 10)));
      }
      bool ok = this->parent_->daikin_command(cmd);
      std::string body = this->parent_->daikin_state_json();
      request->send(ok ? 200 : 400, "application/json", String(body.c_str()));
      return;
    }
    if (url == "/ir" || url == "/ir/") {
      send_html(this->render_page(arg("msg")));
      return;
    }
    if (url == "/ir/events") {
      request->send(200, "application/json", String(this->parent_->events_json().c_str()));
      return;
    }
    if (url == "/ir/status") {
      std::string body = "{\"capturing\":";
      body += this->parent_->capturing() ? "true" : "false";
      body += ",\"captured\":";
      body += this->parent_->has_captured() ? "true" : "false";
      body += ",\"count\":" + std::to_string(this->parent_->candidate().size());
      body += ",\"codes_count\":" + std::to_string(this->parent_->codes().size());
      body += ",\"max_codes\":" + std::to_string(MAX_CODES);
      body += ",\"fw_version\":\"" + std::string(FW_VERSION) + "\"";
      body += ",\"reset_reason\":\"" + std::string(lt_get_reboot_reason_name(lt_get_reboot_reason())) + "\"";
      body += ",\"heap_free\":" + std::to_string(ESP.getFreeHeap());
      body += ",\"flash_used\":736000,\"flash_total\":1083136";
      body += ",\"ram_static\":48600,\"ram_total\":262144";
      body += ",\"uptime_s\":" + std::to_string(millis() / 1000UL);
      body += ",\"fan_running\":";
      body += this->parent_->fan_running() ? "true" : "false";
      body += ",\"fan_hz\":" + std::to_string(this->parent_->fan_hz());
      body += ",\"timings_csv\":\"" + timings_csv(this->parent_->candidate()) + "\"}";
      request->send(200, "application/json", String(body.c_str()));
      return;
    }
    if (url == "/ir/export") {
      std::string body = this->parent_->export_json();
      auto *resp = request->beginResponse(200, "application/json", String(body.c_str()));
      resp->addHeader("Content-Disposition", "attachment; filename=codici-ir.json");
      request->send(resp);
      return;
    }
    if (!is_post) {
      request->send(405, "text/plain", "Metodo non consentito");
      return;
    }
    if (url == "/ir/capture") {
      this->parent_->start_capture();
      redirect_ir("cattura");
    } else if (url == "/ir/save") {
      std::string tm = arg("timings");
      bool ok;
      if (!tm.empty()) {
        IrCode code;
        code.name = sanitize_text(arg("name"), 32);
        if (code.name.empty())
          code.name = "Codice";
        code.group = sanitize_text(arg("group"), 24);
        if (code.group.empty())
          code.group = "Generale";
        long f = std::strtol(arg("freq").c_str(), nullptr, 10);
        code.freq = f > 0 ? static_cast<uint32_t>(f) : 38000;
        code.timings = parse_timings_csv(tm);
        ok = this->parent_->save_code(code);
      } else {
        long f = std::strtol(arg("freq").c_str(), nullptr, 10);
        ok = this->parent_->save_candidate(arg("name"), arg("group"), f > 0 ? static_cast<uint32_t>(f) : 38000);
      }
      if (ok)
        this->parent_->clear_candidate();
      redirect_ir(ok ? "salvato" : "errore");
    } else if (url == "/ir/send") {
      long id = std::strtol(arg("id").c_str(), nullptr, 10);
      long rep = std::strtol(arg("repeat").c_str(), nullptr, 10);
      if (id >= 0)
        this->parent_->send_code_repeat(static_cast<size_t>(id), rep > 0 ? static_cast<uint32_t>(rep) : 1);
      redirect_ir("inviato");
    } else if (url == "/ir/testraw") {
      long f = std::strtol(arg("freq").c_str(), nullptr, 10);
      auto tm = normalize_timings(parse_timings_csv(arg("timings")));
      this->parent_->send_timings(tm, f > 0 ? static_cast<uint32_t>(f) : 38000);
      redirect_ir("provato");
    } else if (url == "/ir/update") {
      long id = std::strtol(arg("id").c_str(), nullptr, 10);
      long f = std::strtol(arg("freq").c_str(), nullptr, 10);
      bool ok = false;
      if (id >= 0)
        ok = this->parent_->update_code(static_cast<size_t>(id), arg("name"), arg("group"),
                                        f > 0 ? static_cast<uint32_t>(f) : 38000);
      redirect_ir(ok ? "aggiornato" : "errore");
    } else if (url == "/ir/delete") {
      long id = std::strtol(arg("id").c_str(), nullptr, 10);
      if (id >= 0)
        this->parent_->delete_code(static_cast<size_t>(id));
      redirect_ir("eliminato");
    } else if (url == "/ir/import") {
      this->parent_->import_json(arg("json"));
      redirect_ir("importato");
    } else {
      request->send(404, "text/plain", "Non trovato");
    }
#else
    request->send(501, "text/plain", "Non supportato su questa piattaforma");
#endif
  }

 protected:
std::string render_daikin() {
    std::string h;
    h += R"HTML(<!DOCTYPE html><html lang="it"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Telecomando Daikin HPGS02 — S06</title><style>
body{margin:0;height:100vh;height:100svh;height:100dvh;overflow:hidden;font-family:system-ui,-apple-system,Segoe UI,Roboto,Arial;background:radial-gradient(1100px 560px at 50% -10%,#17293f,#0d1117);color:#e6edf3;padding:6px 8px;box-sizing:border-box}
a.back{color:#6db9e8;font-size:13px;text-decoration:none;margin:0 8px}
.wrap{max-width:430px;height:100%;margin:0 auto;display:flex;flex-direction:column;align-items:center;justify-content:center;text-align:center}
#stato{color:#6db9e8;min-height:16px;font-size:12px;margin:4px 4px 6px;white-space:nowrap;overflow:hidden;text-overflow:ellipsis;max-width:96vw}
.stage{container-type:inline-size;width:min(348px,92vw,calc((100vh - 64px) * 168 / 437));width:min(348px,92vw,calc((100dvh - 64px) * 168 / 437));margin:0 auto;flex:none}
.remote{position:relative;width:100%;aspect-ratio:168/437;background:linear-gradient(100deg,#eceef0 0%,#fbfbfc 30%,#f4f5f6 62%,#e2e5e7 100%);border-radius:17cqw / 14.5cqw;border:.5cqw solid #c6cacd;box-shadow:inset 0 .5cqw 0 #fff,inset 0 -2cqw 4cqw rgba(0,0,0,.07),0 5cqw 11cqw rgba(0,0,0,.55);box-sizing:border-box;color:#333}
.remote::before,.remote::after{content:"";position:absolute;top:11.5cqw;bottom:11.5cqw;width:.9cqw;background:linear-gradient(rgba(0,0,0,.16),rgba(0,0,0,.05));border-radius:1cqw}
.remote::before{left:4.6cqw}.remote::after{right:4.6cqw}
.bezel{position:absolute;left:10cqw;top:11cqw;width:79.6cqw;height:85.6cqw;background:linear-gradient(160deg,#d6d9de,#c8ccd2 45%,#bcc1c7);border:.4cqw solid #a8adb3;border-radius:4.2cqw;box-shadow:inset 0 .6cqw .6cqw rgba(255,255,255,.65),inset 0 -.6cqw 1.2cqw rgba(0,0,0,.18);box-sizing:border-box}
.lcd{position:absolute;left:15cqw;top:16.5cqw;width:69.6cqw;height:74.6cqw;background:linear-gradient(170deg,#c2dedc,#a9cbc9 55%,#9fc3c2);border:.7cqw solid #7c8488;border-radius:1.4cqw;box-shadow:inset 0 1.2cqw 2.4cqw rgba(0,0,0,.3),0 .3cqw 0 rgba(255,255,255,.5);box-sizing:border-box;color:#182622;overflow:hidden}
.lcdLeft{position:absolute;left:0;top:3.8cqw;width:13.8cqw;height:52cqw;border-right:.55cqw solid #182622;display:flex;flex-direction:column;align-items:center;justify-content:space-around}
.lcdLeft span{display:flex;align-items:center;justify-content:center;width:7.2cqw;height:7.2cqw;opacity:.18;filter:grayscale(1) brightness(.55);transition:opacity .15s,filter .15s}
.lcdLeft span.on{opacity:1;filter:none}
.lcdLeft span svg{width:6.2cqw;height:6.2cqw;display:block}
.lcdMode{position:absolute;left:17.2cqw;top:4cqw;width:7.2cqw;height:7.2cqw;display:flex;align-items:center;justify-content:center;opacity:.16;filter:grayscale(1) brightness(.55)}
.lcdMode.on{opacity:1;filter:none}
.lcdMode svg{width:6.4cqw;height:6.4cqw;display:block}
.lcdFlags{position:absolute;left:17cqw;top:14.2cqw;display:flex;gap:1.5cqw;font-size:4.6cqw;line-height:1}
.lcdFlags span{opacity:.14}.lcdFlags span.on{opacity:1}
.lcdTemp{position:absolute;right:2cqw;top:10.5cqw;font-family:ui-monospace,Consolas,monospace;font-size:19cqw;line-height:.92;font-weight:400;letter-spacing:-.4cqw}
.lcdTemp small{font-size:4.6cqw;vertical-align:top;letter-spacing:0;margin-left:-.4cqw}
.lcdFanIcon{position:absolute;left:17.4cqw;top:40cqw;font-size:4.5cqw;line-height:1;font-weight:700}
.bars{position:absolute;right:2cqw;top:34.5cqw;height:15cqw;display:flex;align-items:flex-end;gap:1.2cqw}
.bars i{display:block;width:9cqw;background:#182622;opacity:.14}
.bars i.on{opacity:1}
.bars i:nth-child(1){height:4cqw}.bars i:nth-child(2){height:8cqw}.bars i:nth-child(3){height:12cqw}
.lcdLine{position:absolute;left:17cqw;right:0;top:53.5cqw;height:.6cqw;background:#182622}
.lcdBot{position:absolute;left:4.8cqw;top:57cqw;right:2.4cqw;display:flex;align-items:baseline;gap:1.8cqw}
.clock{font-family:ui-monospace,Consolas,monospace;font-size:7.6cqw;letter-spacing:.25cqw;line-height:1}
.lcdModeTxt{position:absolute;right:2.4cqw;top:56.2cqw;font-size:3cqw;font-weight:700;letter-spacing:.12cqw;text-transform:uppercase;line-height:1.1}
.lcdTimers{position:absolute;right:2.4cqw;top:60.6cqw;font-size:2.2cqw;font-weight:700;text-align:right;line-height:1.2;letter-spacing:.04cqw}
.ctl{position:absolute;display:block}
.ctl .lbl{position:absolute;top:100%;left:50%;transform:translateX(-50%);font-size:3.6cqw;font-weight:500;letter-spacing:.04cqw;color:#3c4045;margin-top:.85cqw;white-space:nowrap;text-transform:uppercase;line-height:1.1}
.rbtn{position:relative;display:flex;align-items:center;justify-content:center;width:100%;height:100%;margin:0;appearance:none;-webkit-appearance:none;background:linear-gradient(180deg,#dedfe1 0%,#d3d5d7 58%,#c6c8cb 100%);border:.55cqw solid #1b1e23;cursor:pointer;box-shadow:inset 0 .45cqw .35cqw rgba(255,255,255,.78),inset 0 -.35cqw .4cqw rgba(0,0,0,.1),0 .2cqw 0 rgba(255,255,255,.7);color:rgba(95,100,108,.45);padding:0;line-height:1;box-sizing:border-box}
.rbtn svg{width:6.2cqw;height:6.2cqw;pointer-events:none;filter:drop-shadow(0 .22cqw 0 rgba(255,255,255,.65))}
.rbtn:active{transform:translateY(.25cqw);filter:brightness(.95);box-shadow:inset 0 .25cqw .4cqw rgba(0,0,0,.16)}
.rbtn.oval{border-radius:999px}
.rbtn.power{border-radius:22%;background:linear-gradient(180deg,#98ddb8 0%,#86cfa8 55%,#78c39b 100%);border:.55cqw solid #1b221e;box-shadow:inset 0 .5cqw .45cqw rgba(255,255,255,.55),inset 0 -.45cqw .5cqw rgba(0,0,0,.12),0 .2cqw 0 rgba(255,255,255,.7);color:rgba(28,82,54,.45)}
.rbtn.power svg{width:11.5cqw;height:11.5cqw;filter:drop-shadow(0 .25cqw 0 rgba(255,255,255,.35))}
.rbtn.soon{opacity:.58}
.rocker{position:absolute;left:68cqw;top:135.8cqw;width:18.2cqw;height:34.4cqw;border-radius:4.4cqw;background:linear-gradient(180deg,#eceeef,#d2d5d8);border:.6cqw solid #1b1f23;box-shadow:inset 0 .5cqw .5cqw #fff,0 .4cqw .8cqw rgba(0,0,0,.25);display:flex;flex-direction:column;overflow:hidden}
.rocker span{flex:1;display:flex;align-items:center;justify-content:center;font-size:5.6cqw;color:#6f757c;cursor:pointer;position:relative;user-select:none}
.rocker span:first-child{border-bottom:.3cqw solid rgba(0,0,0,.12)}
.rocker span:active{background:rgba(31,111,235,.18)}
.timerBox{position:absolute;left:9.5cqw;top:178.7cqw;width:81cqw;height:41.5cqw;border-radius:3.5cqw;border:.3cqw solid rgba(74,88,104,.22);background:rgba(255,255,255,.22);box-shadow:inset 0 .3cqw .6cqw rgba(255,255,255,.55),0 .2cqw .5cqw rgba(0,0,0,.04);pointer-events:none;box-sizing:border-box}
.timerLbl{position:absolute;left:38cqw;top:186.2cqw;width:24cqw;text-align:center;font-size:3.6cqw;font-weight:500;letter-spacing:.14cqw;color:#3c4045}
.brand{position:absolute;left:0;right:0;top:229.2cqw;display:flex;align-items:center;justify-content:center;gap:2.2cqw;color:#565b61}
.brand .mark{width:8.4cqw;height:7.6cqw;background:#565b61;clip-path:polygon(0 0,100% 0,100% 26%,38% 100%,0 100%);flex:none}
.brand .word{font-size:8cqw;font-weight:800;letter-spacing:.1cqw;font-style:italic}
.model{position:absolute;left:0;right:0;top:244.7cqw;text-align:center;color:#6b7177;font-size:4.3cqw;letter-spacing:.85cqw;font-weight:600}
@media (max-width:380px){body{padding:8px 6px 20px}}
</style></head><body><div class="wrap">
<div><a class="back" href="/">← Dashboard</a><span id="realSt" style="display:inline-flex;align-items:center;gap:4px;font-size:12px;font-weight:700;padding:2px 9px;border-radius:999px;border:1px solid #30363d;background:#161b22;color:#8b949e;margin:0 4px">○ --</span><a class="back" href="/ir">Libreria IR →</a></div>
<p id="stato">Telecomando Daikin WRC-HPC attivo — stato sincronizzato.</p>
<div class="stage"><div class="remote">
<div class="bezel"></div>
<div class="lcd">
  <div class="lcdLeft">
    <span id="icCool" title="Freddo"><svg viewBox="0 0 24 24" fill="none" stroke="#1e9ee8" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M12 2.5v19M3.8 7.2l16.4 9.6M20.2 7.2L3.8 16.8"/><path d="M9.5 4.8L12 7.2l2.5-2.4M9.5 19.2L12 16.8l2.5 2.4M5 10.6l2.4-.5-.6-2.4M19 13.4l-2.4.5.6 2.4M19 10.6l-2.4-.5.6-2.4M5 13.4l2.4.5-.6 2.4"/></svg></span>
    <span id="icDry" title="Deumidifica"><svg viewBox="0 0 24 24"><path d="M12 2.8C9.2 7.2 5.8 11 5.8 14.8a6.2 6.2 0 0 0 12.4 0C18.2 11 14.8 7.2 12 2.8z" fill="#2b7be9" stroke="#1952a8" stroke-width="1.2"/><path d="M9.2 14.8a2.8 2.8 0 0 0 2.6 2.8" fill="none" stroke="#cfe8ff" stroke-width="1.4" stroke-linecap="round"/></svg></span>
    <span id="icFan" title="Ventola"><svg viewBox="0 0 24 24"><path d="M12 12c-1.8-1-3-3.5-2-6.5.8-2.3 3.2-2.8 4.2-1 .9 1.6.1 4.2-2.2 7.5z" fill="#2f6f6a"/><path d="M12 12c1-1.8 3.5-3 6.5-2 2.3.8 2.8 3.2 1 4.2-1.6.9-4.2.1-7.5-2.2z" fill="#2f6f6a"/><path d="M12 12c1.8 1 3 3.5 2 6.5-.8 2.3-3.2 2.8-4.2 1-.9-1.6-.1-4.2 2.2-7.5z" fill="#2f6f6a"/><path d="M12 12c-1 1.8-3.5 3-6.5 2-2.3-.8-2.8-3.2-1-4.2 1.6-.9 4.2-.1 7.5 2.2z" fill="#2f6f6a"/><circle cx="12" cy="12" r="2.2" fill="#182622"/></svg></span>
    <span id="icHeat" title="Caldo"><svg viewBox="0 0 24 24"><g stroke="#e07a00" stroke-width="2" stroke-linecap="round"><path d="M12 2.2v2.4M12 19.4v2.4M2.2 12h2.4M19.4 12h2.4M5.1 5.1l1.7 1.7M17.2 17.2l1.7 1.7M18.9 5.1l-1.7 1.7M6.8 17.2l-1.7 1.7"/></g><circle cx="12" cy="12" r="4.8" fill="#ffb020" stroke="#e07a00" stroke-width="1.3"/></svg></span>
  </div>
  <span class="lcdMode" id="icSwing" title="Swing"><svg viewBox="0 0 24 24" fill="none" stroke="#182622" stroke-width="2.1" stroke-linecap="round"><path d="M5 6.5c3.5-.8 7.5 1.8 13.5 5.2"/><path d="M4.5 11.5c3.5-.8 7.5 1.8 13.5 5.2"/><path d="M4 16.5c3.5-.8 7.5 1.8 13.5 5.2"/></svg></span>
  <div class="lcdFlags"><span id="icTurbo">↻</span><span id="icQuiet">🔇</span><span id="icSleep">★</span></div>
  <div class="lcdTemp"><span id="lcdTemp">--</span><small>°C</small></div>
  <span class="lcdFanIcon" id="lcdFanLbl">AUTO</span>
  <div class="bars" id="lcdFan"><i></i><i></i><i></i></div>
  <div class="lcdLine"></div>
  <div class="lcdBot"><span class="clock" id="lcdClock">--:--</span></div>
  <span class="lcdModeTxt" id="lcdModeTxt">OFF</span>
  <span class="lcdTimers" id="lcdTimers"></span>
</div>
<div class="ctl" style="left:13cqw;top:103cqw;width:19cqw;height:10.8cqw"><button type="button" class="rbtn oval" data-cmd="swing" data-label="Swing" onclick="sendCmd(this)" aria-label="Swing"><svg viewBox="0 0 24 24" aria-hidden="true"><path d="M12 4.5c2.5 0 4.8 1.4 6 3.5l1.5-.8-1.2 3.8-3.6-1.4 1.4-.8c-.8-1.4-2.3-2.3-4.1-2.3-1.2 0-2.3.4-3.2 1.1L7.3 5.9C8.6 5 10.2 4.5 12 4.5zm7.2 8.7c-.2 2.9-2 5.4-4.6 6.5l.6 1.5-3.8-1.1 1.4-3.6.6 1.4c1.8-.8 3-2.5 3.2-4.5l2.6-.2zM5.6 15.8c-1.4-2.4-1.3-5.4.3-7.7l-1.4-.9 3.8-.9-.1 3.9-1.2-.8c-1.1 1.6-1.1 3.8-.1 5.5l-1.3.9z" fill="currentColor"/></svg></button><span class="lbl">Swing</span></div>
<div class="ctl" style="left:37.5cqw;top:100cqw;width:24.5cqw;height:22.6cqw"><button type="button" class="rbtn power" id="btnPwr" data-cmd="power_smart" data-label="Power" aria-label="Power (tieni premuto per toggle forzato)"><svg viewBox="0 0 24 24" aria-hidden="true"><path d="M12 3.5v8M7.2 6.2a7.2 7.2 0 1 0 9.6 0" fill="none" stroke="currentColor" stroke-width="2.1" stroke-linecap="round"/></svg></button></div>
<div class="ctl" style="left:68cqw;top:103cqw;width:19cqw;height:10.8cqw"><button type="button" class="rbtn oval" data-cmd="fan" data-label="Fan" onclick="sendCmd(this)" aria-label="Fan"><svg viewBox="0 0 24 24" aria-hidden="true"><path d="M12 12c-1-3.5 1-7.5 3.8-7.5 2.4 0 2.7 3 .2 5.4-1 .9-2.4 1.6-4 2.1zm0 0c3.5.9 6.5 3.5 5 6-1.2 2-3.9.9-4.7-2.4-.3-1.2-.3-2.5-.3-3.6zm0 0c-2.5 2.6-6.5 3-7.8.5-1.1-2.1 1.4-3.7 4.4-2.8 1.2.4 2.4 1.2 3.4 2.3z" fill="currentColor"/><circle cx="12" cy="12" r="1.7" fill="currentColor"/></svg></button><span class="lbl">Fan</span></div>
<div class="ctl" style="left:13cqw;top:137.6cqw;width:19cqw;height:10.8cqw"><button type="button" class="rbtn oval" data-cmd="turbo" data-label="Turbo" onclick="sendCmd(this)" aria-label="Turbo"></button><span class="lbl">Turbo</span></div>
<div class="ctl" style="left:40.5cqw;top:137.6cqw;width:19cqw;height:10.8cqw"><button type="button" class="rbtn oval" data-cmd="mode" data-label="Mode" onclick="sendCmd(this)" aria-label="Mode"></button><span class="lbl">Mode</span></div>
<div class="ctl" style="left:13cqw;top:157.4cqw;width:19cqw;height:10.8cqw"><button type="button" class="rbtn oval" data-cmd="quiet" data-label="Quiet" onclick="sendCmd(this)" aria-label="Quiet"></button><span class="lbl">Quiet</span></div>
<div class="ctl" style="left:40.5cqw;top:157.4cqw;width:19cqw;height:10.8cqw"><button type="button" class="rbtn oval" data-cmd="sleep" data-label="Sleep" onclick="sendCmd(this)" aria-label="Sleep"><svg viewBox="0 0 24 24" aria-hidden="true"><path d="M12 3.5l2.5 5.2 5.7.8-4.1 4 1 5.7-5.1-2.7-5.1 2.7 1-5.7-4.1-4 5.7-.8z" fill="currentColor"/></svg></button><span class="lbl">Sleep</span></div>
<div class="rocker" role="group" aria-label="Temperatura"><span onclick="sendRawCmd('temp+','Temp +')">▲</span><span onclick="sendRawCmd('temp-','Temp −')">▼</span></div>
<div class="timerBox"></div>
<div class="ctl" style="left:13cqw;top:182.8cqw;width:19cqw;height:10.8cqw"><button type="button" class="rbtn oval" data-cmd="timer_on" data-label="Timer On" onclick="sendCmd(this)" aria-label="Timer On"></button><span class="lbl">On</span></div>
<div class="timerLbl">TIMER</div>
<div class="ctl" style="left:68cqw;top:182.8cqw;width:19cqw;height:10.8cqw"><button type="button" class="rbtn oval" data-cmd="timer_off" data-label="Timer Off" onclick="sendCmd(this)" aria-label="Timer Off"></button><span class="lbl">Off</span></div>
<div class="ctl" style="left:13cqw;top:201.2cqw;width:19cqw;height:10.8cqw"><button type="button" class="rbtn oval" data-cmd="timer_cancel" data-label="Cancel On" onclick="sendCmd(this)" aria-label="Cancel On"></button><span class="lbl">Cancel</span></div>
<div class="ctl" style="left:40.5cqw;top:201.2cqw;width:19cqw;height:10.8cqw"><button type="button" class="rbtn oval" data-cmd="clock" data-label="Clock" onclick="sendCmd(this)" aria-label="Clock"></button><span class="lbl">Clock</span></div>
<div class="ctl" style="left:68cqw;top:201.2cqw;width:19cqw;height:10.8cqw"><button type="button" class="rbtn oval" data-cmd="timer_cancel2" data-label="Cancel Off" onclick="sendCmd(this)" aria-label="Cancel Off"></button><span class="lbl">Cancel</span></div>
<div class="brand"><span class="mark"></span><span class="word">DAIKIN</span></div>
<div class="model">HPGS02</div>
</div></div></div>
<script>
const INIT=)HTML";
    h += this->parent_->daikin_state_json();
    h += R"HTML(;
const MODE_TXT={cool:'Freddo',dry:'Deumidifica',fan:'Ventola',heat:'Caldo'};
const FAN_TXT={auto:'AUTO',low:'LOW',med:'MED',high:'HIGH'};
function tickClock(){var d=new Date();document.getElementById('lcdClock').textContent=
  String(d.getHours()).padStart(2,'0')+':'+String(d.getMinutes()).padStart(2,'0');}
function render(s){
  var on=!!s.power||!!s.fan_running;
  document.getElementById('icCool').className=(on&&s.mode==='cool')?'on':'';
  document.getElementById('icDry').className=(on&&s.mode==='dry')?'on':'';
  document.getElementById('icFan').className=(on&&s.mode==='fan')?'on':'';
  document.getElementById('icHeat').className=(on&&s.mode==='heat')?'on':'';
  document.getElementById('icSwing').className=(on&&s.swing)?'lcdMode on':'lcdMode';
  document.getElementById('icTurbo').className=(on&&s.turbo)?'on':'';
  document.getElementById('icQuiet').className=(on&&s.quiet)?'on':'';
  document.getElementById('icSleep').className=(on&&s.sleep)?'on':'';
  document.getElementById('lcdTemp').textContent=on?s.temp:'--';
  document.getElementById('lcdModeTxt').textContent=on?(MODE_TXT[s.mode]||s.mode):'OFF';
  var fLbl=s.turbo?'TURBO':(s.quiet?'QUIET':(FAN_TXT[s.fan]||'AUTO'));
  document.getElementById('lcdFanLbl').textContent=on?fLbl:'';
  var bars=on?(s.turbo?3:(s.quiet?1:(s.fan==='auto'?3:s.fan_idx))):0;
  document.querySelectorAll('#lcdFan i').forEach(function(el,k){el.className=k<bars?'on':'';});
  var tm=[];
  if(s.timer_on)tm.push('ON '+s.timer_on_time);
  if(s.timer_off)tm.push('OFF '+s.timer_off_time);
  document.getElementById('lcdTimers').innerHTML=tm.join('<br>');
  var rs=document.getElementById('realSt');
  if(rs){
    if(s.fan_running){rs.textContent='● ACCESO ('+(s.fan_hz||0)+' Hz)';rs.style.color='#3fb950';rs.style.borderColor='rgba(63,185,80,.45)';}
    else{rs.textContent='○ SPENTO';rs.style.color='#8b949e';rs.style.borderColor='#30363d';}
  }
}
async function sendRawCmd(cmd,label){
  var st=document.getElementById('stato');
  var d=new Date();
  st.textContent='Invio '+label+'…';
  try{
    var body=new URLSearchParams({cmd:cmd,ch:String(d.getHours()),cm:String(d.getMinutes())});
    var r=await fetch('/daikin/cmd',{method:'POST',body:body});
    if(!r.ok){st.textContent='Errore comando: '+label;return;}
    var s=await r.json();
    render(s);
    if(cmd==='timer_on')st.textContent='Timer ON: '+s.timer_on_time;
    else if(cmd==='timer_off')st.textContent='Timer OFF: '+s.timer_off_time;
    else if(cmd==='timer_cancel')st.textContent='Timer ON annullato.';
    else if(cmd==='timer_cancel2')st.textContent='Timer OFF annullato.';
    else if(cmd==='clock')st.textContent='Orologio sincronizzato: '+String(d.getHours()).padStart(2,'0')+':'+String(d.getMinutes()).padStart(2,'0');
    else st.textContent='Inviato: '+label+' ('+(s.power?(MODE_TXT[s.mode]+' '+s.temp+'°C · '+(s.turbo?'Turbo':s.quiet?'Quiet':FAN_TXT[s.fan])):'OFF')+')';
  }catch(e){st.textContent='Errore di rete.';}
}
function sendCmd(el){sendRawCmd(el.dataset.cmd,el.dataset.label);}
(function(){
  var btn=document.getElementById('btnPwr');if(!btn)return;
  var tmr=null,longFired=false;
  function start(){longFired=false;tmr=setTimeout(function(){longFired=true;sendRawCmd('power_force','Power (forzato)');},700);}
  function end(){if(tmr){clearTimeout(tmr);tmr=null;}if(!longFired)sendRawCmd('power_smart','Power');}
  btn.addEventListener('pointerdown',start);
  btn.addEventListener('pointerup',end);
  btn.addEventListener('pointercancel',function(){if(tmr){clearTimeout(tmr);tmr=null;}});
  btn.addEventListener('pointerleave',function(){if(tmr){clearTimeout(tmr);tmr=null;}});
})();
async function pollState(){try{var r=await fetch('/daikin/state');if(r.ok)render(await r.json());}catch(e){}}
tickClock();setInterval(tickClock,15000);
setInterval(pollState,3000);
render(INIT);
</script><div style="position:fixed;left:12px;bottom:8px;font-size:11px;color:rgba(139,148,158,.72);font-family:system-ui,Arial,sans-serif;pointer-events:none;z-index:999">Riskio#87 · v2.2</div></body></html>)HTML";
    return h;
  }

  std::string render_page(const std::string &msg) {
    std::string banner;
    if (msg == "salvato")
      banner = "✅ Codice salvato.";
    else if (msg == "inviato")
      banner = "📡 Comando inviato.";
    else if (msg == "provato")
      banner = "📡 Tempi inviati in prova.";
    else if (msg == "aggiornato")
      banner = "✅ Codice aggiornato (tempi ripuliti).";
    else if (msg == "eliminato")
      banner = "🗑️ Codice eliminato.";
    else if (msg == "importato")
      banner = "✅ Importazione completata.";
    else if (msg == "cattura")
      banner = "📡 In ascolto… punta il telecomando verso il ricevitore e premi un tasto.";
    else if (msg == "errore")
      banner = "⚠️ Operazione non riuscita: controlla i dati inseriti.";

    std::string h =
        "<!DOCTYPE html><html lang=\"it\"><head><meta charset=\"utf-8\">"
        "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
        "<title>S06 IR Blaster — Libreria codici IR</title><style>"
        ":root{--bg:#0d1117;--card:rgba(22,27,34,.92);--line:#30363d;--txt:#e6edf3;--muted:#8b949e;--blue:#1f6feb;--green:#238636;--red:#b63e3e;--accent:#6db9e8}"
        "*{box-sizing:border-box}body{margin:0;font-family:system-ui,-apple-system,Segoe UI,Roboto,Arial;background:radial-gradient(1200px 600px at 50% -10%,#17293f 0%,#0d1117 65%) fixed;color:var(--txt);min-height:100vh}"
        "header{position:sticky;top:0;background:rgba(13,17,23,.88);backdrop-filter:blur(10px);border-bottom:1px solid var(--line);padding:14px 20px;z-index:5}"
        "header .hwrap{max-width:1020px;margin:0 auto;display:flex;justify-content:space-between;align-items:center;gap:12px;flex-wrap:wrap}"
        "header h1{font-size:19px;margin:0;display:flex;align-items:center;gap:8px}header .row{display:flex;gap:8px;flex-wrap:wrap;align-items:center}"
        "main{max-width:1020px;margin:0 auto;padding:18px 16px 64px}"
        "section{background:var(--card);border:1px solid var(--line);border-radius:16px;padding:18px 20px;margin:16px 0;box-shadow:0 10px 30px rgba(0,0,0,.32)}"
        ".cols{display:grid;grid-template-columns:1fr 1.25fr;gap:16px}@media(max-width:760px){.cols{grid-template-columns:1fr}}"
        "h2{font-size:16px;margin:0 0 10px;display:flex;align-items:center;gap:8px}h3{font-size:14px;margin:18px 0 8px;color:var(--accent);text-transform:uppercase;letter-spacing:.06em}"
        "input,select,textarea{background:#0d1117;color:var(--txt);border:1px solid var(--line);border-radius:10px;padding:10px 11px;margin:4px 0;width:100%;font-size:14px}"
        "input:focus,select:focus,textarea:focus{outline:none;border-color:#58a6ff;box-shadow:0 0 0 3px rgba(88,166,255,.18)}"
        "textarea{height:92px;font-family:ui-monospace,Consolas,monospace;font-size:12px}"
        "label{color:var(--muted);font-size:13px;display:block;margin-top:8px}"
        "button{background:linear-gradient(135deg,#1f6feb,#388bfd);color:#fff;border:0;padding:10px 16px;margin:8px 6px 4px 0;cursor:pointer;border-radius:10px;font-weight:600;transition:transform .12s,filter .12s}"
        "button:hover{filter:brightness(1.12);transform:translateY(-1px)}button.send{background:linear-gradient(135deg,#238636,#2ea043)}button.danger{background:var(--red)}"
        "button.ghost{background:#21262d;border:1px solid var(--line)}"
        ".grid{display:grid;grid-template-columns:repeat(auto-fill,minmax(275px,1fr));gap:12px}"
        ".code{border:1px solid var(--line);border-radius:14px;padding:14px;background:rgba(13,17,23,.82);transition:border-color .15s,transform .15s}"
        ".code:hover{border-color:#58a6ff;transform:translateY(-1px)}"
        ".code .name{font-weight:700;font-size:16px}.code .meta{color:var(--muted);font-size:12px;margin:5px 0 10px}"
        ".badge{display:inline-flex;align-items:center;border:1px solid var(--line);background:#0d1117;border-radius:999px;padding:3px 10px;font-size:12px;color:var(--muted);margin-right:6px;font-weight:600}"
        "details{margin-top:8px;color:var(--muted);font-size:12px;white-space:pre-wrap;word-break:break-all}"
        ".banner{background:rgba(31,111,235,.15);border:1px solid #388bfd;border-radius:12px;padding:12px 16px;margin:14px 0;font-weight:600}"
        ".bar{height:8px;background:#21262d;border-radius:99px;overflow:hidden;margin:12px 0 4px}"
        ".bar>i{display:block;height:100%;width:0;background:linear-gradient(90deg,#1f6feb,#58a6ff);transition:width .3s linear}"
        "a.btnlink{color:#fff;text-decoration:none;background:#21262d;border:1px solid var(--line);padding:8px 14px;border-radius:999px;font-size:13px;font-weight:600;transition:filter .15s}"
        "a.btnlink:hover{filter:brightness(1.15)}a.btnlink.green{background:linear-gradient(135deg,#238636,#2ea043);border-color:transparent}"
        ".inline{display:inline}select.repeat{width:auto;display:inline-block;padding:9px;margin-right:4px}"
        "</style></head><body><header><div class=\"hwrap\"><h1>📡 S06 IR Blaster</h1><div class=\"row\">"
        "<a class=\"btnlink\" href=\"/\">← Dashboard</a><a class=\"btnlink green\" href=\"/daikin\">🎛️ Daikin</a>"
        "<a class=\"btnlink\" href=\"/ir/export\">⬇ JSON</a>"
        "<span class=\"badge\">" +
        std::to_string(this->parent_->codes().size()) + " / " + std::to_string(MAX_CODES) +
        " codici</span></div></div></header><main>";

    if (!banner.empty())
      h += "<div class=\"banner\">" + html_escape(banner) + "</div>";

    h += "<div class=\"cols\"><section><h2>🎛️ Cattura un nuovo codice</h2><p style=\"color:var(--muted);margin-top:0;font-size:14px\">Premi il pulsante, poi punta il telecomando verso il ricevitore frontale e premi il tasto da imparare.</p>";
    h += "<form method=\"post\" action=\"/ir/capture\"><button type=\"submit\">📡 Cattura (ascolto 20 s)</button>"
         "<div id=\"stato\" style=\"color:var(--accent);font-size:13px;margin-top:8px;min-height:18px\">";
    if (this->parent_->capturing() && !this->parent_->has_captured())
      h += "In ascolto…";
    else if (this->parent_->has_captured())
      h += "Codice catturato: compila nome/gruppo a fianco e salva.";
    h += "</div><div class=\"bar\"><i id=\"prog\"></i></div></form></section>";

    h += "<section><h2>💾 Salva codice</h2>"
         "<form method=\"post\" action=\"/ir/save\">"
         "<label>Nome <input name=\"name\" maxlength=\"32\" placeholder=\"Es. Power\"></label>"
         "<label>Gruppo (dispositivo) <input name=\"group\" maxlength=\"24\" placeholder=\"Es. TV Sala\"></label>"
         "<label>Frequenza portante "
         "<select name=\"freq\"><option value=\"38000\">38000 Hz</option><option value=\"40000\">40000 Hz (Sony)</option>"
         "<option value=\"36000\">36000 Hz</option><option value=\"56000\">56000 Hz</option></select></label>"
         "<label>Tempi RAW (µs: + segnale, − silenzio) "
         "<textarea id=\"timings\" name=\"timings\" placeholder=\"4300,-900,4300,-900,...\">" +
         html_escape(timings_csv(this->parent_->candidate())) +
         "</textarea></label>"
         "<button type=\"submit\">💾 Salva codice</button>"
         "<button type=\"submit\" formaction=\"/ir/testraw\" class=\"ghost\">▶ Prova RAW</button>"
         "<button type=\"button\" class=\"ghost\" onclick=\"copyTimings(this)\">⧉ Copia</button>"
         "</form></section></div>";

    h += "<section><h2>🔍 Codici salvati</h2>"
         "<input id=\"cerca\" type=\"search\" placeholder=\"Cerca per nome o gruppo…\" oninput=\"filtra(this.value)\">";

    // Group codes preserving first-appearance order of groups.
    std::vector<std::string> groups;
    for (auto &c : this->parent_->codes()) {
      if (std::find(groups.begin(), groups.end(), c.group) == groups.end())
        groups.push_back(c.group);
    }
    for (auto &gname : groups) {
      h += "<h3 data-group-search>" + html_escape(gname) + "</h3><div class=\"grid\">";
      for (size_t i = 0; i < this->parent_->codes().size(); i++) {
        const auto &code = this->parent_->codes()[i];
        if (code.group != gname)
          continue;
        std::string search = html_escape(code.name + " " + code.group);
        h += "<div class=\"code\" data-search=\"" + search + "\"><div class=\"name\">" + html_escape(code.name) +
             "</div><div class=\"meta\"><span class=\"badge\">" + html_escape(code.group) + "</span>" +
             std::to_string(code.freq) + " Hz · " + std::to_string(code.timings.size()) + " tempi</div>";
        h += "<form method=\"post\" action=\"/ir/send\" class=\"inline\">"
             "<input type=\"hidden\" name=\"id\" value=\"" +
             std::to_string(i) +
             "\"><select class=\"repeat\" name=\"repeat\"><option value=\"1\">×1</option><option value=\"2\">×2</option>"
             "<option value=\"3\">×3</option><option value=\"5\">×5</option></select>"
             "<button type=\"submit\" class=\"send\">📡 Invia</button></form>";
        h += "<details><summary>✏️ Modifica nome/gruppo/frequenza</summary>"
             "<form method=\"post\" action=\"/ir/update\">"
             "<input type=\"hidden\" name=\"id\" value=\"" +
             std::to_string(i) + "\">"
             "<label>Nome <input name=\"name\" maxlength=\"32\" value=\"" + html_escape(code.name) + "\"></label>"
             "<label>Gruppo <input name=\"group\" maxlength=\"24\" value=\"" + html_escape(code.group) + "\"></label>"
             "<label>Frequenza <select name=\"freq\">";
        for (uint32_t f : {38000u, 40000u, 36000u, 56000u}) {
          h += "<option value=\"" + std::to_string(f) + "\"" + (f == code.freq ? " selected" : "") + ">" +
               std::to_string(f) + " Hz</option>";
        }
        h += "</select></label><button type=\"submit\">Salva modifiche</button></form></details>";
        h += "<details><summary>Tempi RAW</summary>" + html_escape(timings_csv(code.timings)) + "</details>";
        h += "<form method=\"post\" action=\"/ir/delete\" class=\"inline\" onsubmit=\"return confirm('Eliminare questo codice?')\">"
             "<input type=\"hidden\" name=\"id\" value=\"" +
             std::to_string(i) + "\"><button type=\"submit\" class=\"danger\">Elimina</button></form>";
        h += "</div>";
      }
      h += "</div>";
    }
    if (this->parent_->codes().empty())
      h += "<p style=\"color:var(--muted)\">Nessun codice salvato: cattura il primo dal pannello qui sopra.</p>";
    h += "</section>";

    h += "<section><h2>🛠️ Debug Daikin 64-bit</h2>"
         "<p style=\"color:var(--muted);margin-top:0\">Ultimo frame pronto per la trasmissione e stato corrente del telecomando Daikin.</p>"
         "<pre id=\"dkDbg\" style=\"background:#0d1117;border:1px solid var(--line);border-radius:8px;padding:10px;overflow:auto;font-size:12px;color:var(--accent);margin:0 0 8px\">" +
         html_escape(this->parent_->daikin_state_json()) +
         "</pre><button type=\"button\" class=\"ghost\" onclick=\"loadDaikinDbg()\">↻ Aggiorna stato Daikin</button></section>";

    h += "<section><h2>⬇⬆ Backup libreria</h2>"
         "<p><a style=\"color:var(--accent)\" href=\"/ir/export\">Scarica tutti i codici (JSON)</a></p>"
         "<form method=\"post\" action=\"/ir/import\"><label>Importa JSON "
         "<textarea name=\"json\" placeholder='[{\"name\":\"Power\",\"group\":\"Clima Daikin\",\"freq\":38000,\"timings\":[...]}]'></textarea></label>"
         "<button type=\"submit\">Importa codici</button></form></section>";

    h += R"(<script>
let deadline=Date.now()+20000;
function filtra(q){q=q.toLowerCase();document.querySelectorAll('.code').forEach(el=>{el.style.display=el.dataset.search.toLowerCase().includes(q)?'':'none';});}
function copyTimings(btn){const t=document.getElementById('timings');t.select();navigator.clipboard&&navigator.clipboard.writeText(t.value);btn.textContent='Copiato ✓';setTimeout(()=>btn.textContent='⧉ Copia tempi',1500);}
async function loadDaikinDbg(){const el=document.getElementById('dkDbg');if(!el)return;try{const r=await fetch('/daikin/state');el.textContent=await r.text();}catch(e){el.textContent='Errore caricamento stato.';}}
async function poll(){
  const st=document.getElementById('stato'),pr=document.getElementById('prog');
  try{
    const r=await fetch('/ir/status'); const j=await r.json();
    if(j.capturing){const left=Math.max(0,deadline-Date.now()); if(pr)pr.style.width=(100-left/200)+'%';
      if(st)st.textContent='In ascolto… premi un tasto sul telecomando ('+Math.ceil(left/1000)+'s)'; setTimeout(poll,1000); return;}
    if(j.captured){document.getElementById('timings').value=j.timings_csv;
      if(st)st.textContent='Codice catturato ('+j.count+' tempi): dai un nome/gruppo e salva.'; if(pr)pr.style.width='100%'; return;}
  }catch(e){}
}
poll();
</script><div style="position:fixed;left:12px;bottom:10px;font-size:11px;color:rgba(139,148,158,.72);font-family:system-ui,Arial,sans-serif;pointer-events:none;z-index:999">Riskio#87 · v2.2</div></body></html>)";
    return h;
  }

  S06IRComponent *parent_;
};

void S06IRComponent::setup() {
  this->load_codes();
  this->daikin_load_state_();
  this->log_event(std::string("Boot v") + FW_VERSION + " (" + lt_get_reboot_reason_name(lt_get_reboot_reason()) +
                  "), codici=" + std::to_string(this->codes_.size()));
#ifdef USE_ARDUINO
  pinMode(TACH_GPIO, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(TACH_GPIO), tach_isr, FALLING);
  this->tach_window_ms_ = millis();
  ESP_LOGI(TAG, "Feedback ventola attivo su GPIO%d (INPUT_PULLUP, FALLING, debounce %us)", TACH_GPIO,
           TACH_OFF_DEBOUNCE_S);
#endif
  if (this->receiver_ != nullptr)
    this->receiver_->register_listener(this);
  auto *ws = web_server_base::global_web_server_base;
  if (ws != nullptr)
    ws->add_handler(new IrRequestHandler(this));
  ESP_LOGI(TAG, "S06 IR library: %zu codici caricati (v%s)", this->codes_.size(), FW_VERSION);
}

}  // namespace esphome::s06_ir
