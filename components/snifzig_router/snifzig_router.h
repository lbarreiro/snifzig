#pragma once

#include <atomic>
#include <deque>
#include <map>
#include <string>
#include <vector>
#include "esphome/core/component.h"
#include "esp_zigbee.h"

namespace esphome::snifzig_router {
class Router : public Component {
 public:
  void setup() override;
  void loop() override;
  void start();
  bool take_recovery_boot();
  void reboot_for_recovery();
  bool stop();
  bool stopped() const { return state_ == State::OFF; }
  bool joined() const { return joined_; }
  void pair() { pairing_pending_ = true; }
  bool pairing() const { return state_ == State::RUNNING && steering_; }
  bool try_pair();
  void freeze_report();
  bool take_wifi_request();
  bool report_due() const;

  bool has_page() const { return !reports_.empty(); }
  const std::string &page() const { return reports_.front().front(); }
  void accepted();
  void defer_retry();
  static bool signal(const ezb_app_signal_t *signal);
 private:
  enum class State { OFF, STARTING, RUNNING, STOPPING, ERROR };
  struct Peer {
    uint16_t address{};
    uint32_t child_samples{}, other_samples{}, episodes{}, first_sample{}, last_sample{}, lqi_sum{}, signal_samples{};
    int32_t rssi_sum{};
    uint8_t min_lqi{255};
  };
  static void task(void *arg);
  bool setup_network();
  void sample();
  void read_traffic();
  void append_line(const std::string &line);
  std::atomic<State> state_{State::OFF};
  std::atomic<bool> steering_{false};
  std::atomic<bool> joined_{false};
  std::atomic<unsigned> retry_mode_{0};
  uint32_t last_sample_ms_{}, opened_ms_{}, retry_ms_{}, retry_join_ms_{}, sequence_{}, missed_{};
  uint32_t report_no_{}, overflow_{};
  std::map<uint64_t, Peer> peers_;
  std::deque<std::deque<std::string>> reports_;
  uint32_t last_start_ms_{};
  unsigned dropped_reports_{};
  bool started_before_{};
  bool pairing_pending_{};
  uint64_t rx_{}, tx_{}, failed_{};
  uint32_t last_rx_{}, last_tx_{}, last_failed_{};
  bool have_traffic_{};
};
}  // namespace esphome::snifzig_router
