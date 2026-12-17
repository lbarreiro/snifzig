#pragma once

#include <atomic>
#include <deque>
#include <map>
#include <string>
#include <vector>
#include "esphome/core/component.h"
#include "esp_zigbee.h"
#include "esphome/core/time.h"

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
  void request_time_sync();
  bool close_today(const ESPTime &now, int &scheduled, int delivered);
  void freeze_report(int date = 0);
  bool take_wifi_request();
  bool report_due() const;

  bool has_page() const { return !reports_.empty(); }
  const std::string &page() const { return reports_.front().pages.front(); }
  int accepted();
  void defer_retry();
  static bool signal(const ezb_app_signal_t *signal);

 private:
  enum class State { OFF, STARTING, RUNNING, STOPPING, ERROR };

  struct Peer {
    uint16_t address{};
    uint8_t device_type{3};
    uint8_t depth{};
    uint8_t rx_on_when_idle{};
    uint8_t outgoing_cost{};
    uint8_t last_relationship{3};
    uint32_t child_samples{}, parent_samples{}, sibling_samples{}, other_samples{};
    uint32_t observations{}, episodes{}, first_sample{}, last_sample{};
    uint32_t lqi_sum{}, lqi_samples{};
    uint8_t min_lqi{255}, max_lqi{};
    int32_t rssi_sum{};
    uint32_t rssi_samples{};
  };

  struct Route {
    uint32_t samples{};
    uint32_t active_samples{};
    uint8_t last_status{3};
    uint8_t last_expiry{};
  };

  struct Diagnostics {
    uint32_t relayed_unicast{};
    uint32_t aps_rx_unicast{}, aps_tx_success{}, aps_tx_retry{}, aps_tx_fail{};
    uint32_t route_discovery{}, neighbor_added{}, neighbor_removed{}, neighbor_stale{};
    uint32_t join_indication{}, child_removed{};
    uint32_t nwk_frame_counter_fail{}, aps_frame_counter_fail{};
    uint32_t nwk_decryption_fail{}, aps_decryption_fail{};
    uint32_t buffer_alloc_fail{}, packet_validation_fail{};
  };

  struct DiagnosticSnapshot {
    uint16_t relayed_unicast{};
    uint16_t aps_rx_unicast{}, aps_tx_success{}, aps_tx_retry{}, aps_tx_fail{};
    uint16_t route_discovery{}, neighbor_added{}, neighbor_removed{}, neighbor_stale{};
    uint16_t join_indication{}, child_removed{};
    uint16_t nwk_frame_counter_fail{}, aps_frame_counter_fail{};
    uint16_t nwk_decryption_fail{}, aps_decryption_fail{};
    uint16_t buffer_alloc_fail{}, packet_validation_fail{};
  };

  static void task(void *arg);
  bool setup_network();
  void sample();
  void read_traffic();
  void read_diagnostics();
  void append_line(const std::string &line);

  std::atomic<State> state_{State::OFF};
  std::atomic<bool> steering_{false};
  std::atomic<bool> joined_{false};
  std::atomic<unsigned> retry_mode_{0};

  uint32_t last_sample_ms_{}, opened_ms_{}, retry_ms_{}, retry_join_ms_{}, sequence_{}, missed_{};
  uint32_t report_no_{}, overflow_{}, route_overflow_{};
  std::map<uint64_t, Peer> peers_;
  std::map<uint32_t, Route> routes_;
  struct Report {
    int date{};
    std::deque<std::string> pages;
  };
  std::deque<Report> reports_;

  uint32_t last_start_ms_{};
  unsigned dropped_reports_{};
  bool started_before_{};
  bool pairing_pending_{};

  uint64_t rx_{}, tx_{}, failed_{};
  uint32_t last_rx_{}, last_tx_{}, last_failed_{};
  bool have_traffic_{};

  Diagnostics diagnostics_{};
  DiagnosticSnapshot diagnostic_snapshot_{};
  bool diagnostic_baseline_valid_{};
};
}  // namespace esphome::snifzig_router
