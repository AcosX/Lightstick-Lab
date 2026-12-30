// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <dirent.h>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <type_traits>
#include <unistd.h>
#include <vector>

using std::min;

#define CHECK(expr) do { if (!(expr)) { \
  std::fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #expr); \
  std::exit(1); \
} } while (false)

class String : public std::string {
 public:
  using std::string::string;
  using std::string::operator=;
  String() = default;
  String(const std::string& value) : std::string(value) {}
  explicit String(unsigned n, int = 10) : std::string(std::to_string(n)) {}
  bool isEmpty() const { return empty(); }
  bool endsWith(const std::string& s) const {
    return size() >= s.size() && compare(size() - s.size(), s.size(), s) == 0;
  }
  int indexOf(const char* s) const { return static_cast<int>(find(s)); }
  int indexOf(char c) const { return static_cast<int>(find(c)); }
};

// Observe the two metadata fields under test. All file I/O still uses stdio.
struct JsonDocument {
  String state;
  uint64_t duration = 0;
  struct Field {
    JsonDocument& doc;
    const char* key;
    void operator=(const char* value) {
      if (!strcmp(key, "state")) doc.state = value;
    }
    template <typename T> void operator=(const T& value) {
      if constexpr (std::is_arithmetic_v<T>) {
        if (!strcmp(key, "duration_ms")) doc.duration = static_cast<uint64_t>(value);
      }
    }
  };
  Field operator[](const char* key) { return {*this, key}; }
  bool overflowed() const { return false; }
};

inline void serializeJsonPretty(const JsonDocument& doc, String& json) {
  json = "{\"state\":\"" + doc.state + "\",\"duration_ms\":" + std::to_string(doc.duration) + "}";
}
inline size_t measureJsonPretty(const JsonDocument& doc) {
  String json;
  serializeJsonPretty(doc, json);
  return json.size();
}

#define IRAM_ATTR
constexpr int HEX = 16, RISING = 1, FALLING = 2, CHANGE = 3, INPUT = 0;
using gpio_num_t = int;
inline int gpio_get_level(int) { return 1; }
inline int digitalRead(int) { return 0; }
inline int digitalPinToInterrupt(int pin) { return pin; }
inline void pinMode(int, int) {}
static void (*edgeHandler)() = nullptr;
inline void attachInterrupt(int, void (*handler)(), int) { edgeHandler = handler; }
inline void detachInterrupt(int) { edgeHandler = nullptr; }
static uint64_t nowUs = 1000000;
inline uint32_t millis() { return static_cast<uint32_t>(nowUs / 1000); }
inline int64_t esp_timer_get_time() { return static_cast<int64_t>(nowUs); }
inline uint32_t esp_random() { return 123; }

// Run each real task until it would block. Tests choose when the capture
// task services the FIFO and when a wait instead consumes its timeout.
struct Blocked {};
static bool inWriter = false;
static uint32_t writerWaitMs = 0;
static void (*onWait)() = nullptr;
inline void delay(uint32_t ms) {
  if (inWriter) throw Blocked{};
  nowUs += ms * 1000ULL;
}

constexpr uint32_t portMAX_DELAY = UINT32_MAX;
constexpr int pdTRUE = 1, pdFALSE = 0, pdPASS = 1, portMUX_INITIALIZER_UNLOCKED = 0;
using BaseType_t = int;
using portMUX_TYPE = int;
inline uint32_t pdMS_TO_TICKS(uint32_t ms) { return ms; }
inline void portENTER_CRITICAL(int*) {}
inline void portEXIT_CRITICAL(int*) {}
inline void portYIELD_FROM_ISR() {}

struct Signal { bool ready, binary; };
using SemaphoreHandle_t = Signal*;
inline Signal* xSemaphoreCreateMutex() { return new Signal{true, false}; }
inline Signal* xSemaphoreCreateBinary() { return new Signal{false, true}; }
inline bool xSemaphoreTake(Signal* s, uint32_t ticks) {
  if (inWriter) nowUs += writerWaitMs * 1000ULL;
  if (!s->ready && ticks && s->binary && onWait) onWait();
  if (!s->ready) {
    CHECK(ticks != portMAX_DELAY);
    nowUs += ticks * 1000ULL;
    return false;
  }
  s->ready = false;
  return true;
}
inline bool xSemaphoreGive(Signal* s) {
  CHECK(!s->ready);
  s->ready = true;
  return true;
}

struct Queue {
  size_t capacity, width;
  std::deque<std::vector<unsigned char>> values;
};
using QueueHandle_t = Queue*;
inline Queue* xQueueCreate(size_t capacity, size_t width) {
  return new Queue{capacity, width, {}};
}
inline bool xQueueSend(Queue* q, const void* item, uint32_t ticks) {
  if (q->values.size() == q->capacity) {
    nowUs += ticks * 1000ULL;
    return false;
  }
  auto* bytes = static_cast<const unsigned char*>(item);
  q->values.emplace_back(bytes, bytes + q->width);
  return true;
}
inline bool xQueueSendFromISR(Queue* q, const void* item, int*) {
  return xQueueSend(q, item, 0);
}
inline bool xQueueReceive(Queue* q, void* item, uint32_t ticks) {
  if (q->values.empty()) {
    if (ticks == portMAX_DELAY) throw Blocked{};
    return false;
  }
  memcpy(item, q->values.front().data(), q->width);
  q->values.pop_front();
  return true;
}
inline void xQueueReset(Queue* q) { q->values.clear(); }
inline int xTaskCreatePinnedToCore(void (*)(void*), const char*, int, void*, int, void*, int) {
  return pdPASS;
}

struct Board { uint32_t getPsramSize() { return 8 * 1024 * 1024; } };
static Board ESP;
inline bool psramFound() { return true; }
constexpr int MALLOC_CAP_SPIRAM = 1, MALLOC_CAP_8BIT = 2, ESP_INTR_FLAG_LEVEL1 = 1;
inline void* heap_caps_malloc(size_t n, int) { return std::malloc(n); }
using esp_err_t = int;
constexpr int ESP_OK = 0, FR_OK = 0;
inline const char* esp_err_to_name(int) { return "host"; }
using msc_host_device_handle_t = void*;
using msc_host_vfs_handle_t = void*;
struct msc_host_event_t {
  enum { MSC_DEVICE_CONNECTED, MSC_DEVICE_DISCONNECTED } event;
  struct { int address; } device;
};
struct usb_host_config_t { bool skip_phy_setup; int intr_flags; };
struct esp_vfs_fat_mount_config_t {
  bool format_if_mount_failed;
  int max_files, allocation_unit_size;
};
struct msc_host_driver_config_t {
  bool create_backround_task;
  int task_priority, stack_size, core_id;
  void (*callback)(const msc_host_event_t*, void*);
  void* callback_arg;
};
inline int usb_host_install(const usb_host_config_t*) { return ESP_OK; }
inline int msc_host_install(const msc_host_driver_config_t*) { return ESP_OK; }
inline void usb_host_lib_handle_events(uint32_t, uint32_t*) {}
inline int msc_host_install_device(int, void**) { return ESP_OK; }
inline int msc_host_vfs_register(void*, const char*, const esp_vfs_fat_mount_config_t*, void**) {
  return ESP_OK;
}
inline void msc_host_vfs_unregister(void*) {}
inline void msc_host_uninstall_device(void*) {}
using DWORD = uint32_t;
struct FATFS { uint32_t csize, ssize, n_fatent; };
inline int f_getfree(const char*, DWORD*, FATFS**) { return 1; }
