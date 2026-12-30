#pragma once

#include <atomic>
#include <array>
#include <deque>
#include <map>
#include <string>
#include "driver/temperature_sensor.h"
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
  bool zigbee_first_boot();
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
  const std::string &page() const { return reports_.front().body; }
  int accepted();
  void defer_retry();
  static bool signal(const ezb_app_signal_t *signal);

 private:
  enum class State { OFF, STARTING, RUNNING, STOPPING, ERROR };

  struct Peer {
    uint8_t device_type{};
    bool was_child{};
  };

  static void task(void *arg);
  bool setup_network();
  void sample();
  void read_diagnostics();
  bool begin_commissioning(ezb_bdb_comm_mode_mask_t mode);
  void verify_coordinator(bool periodic = false);
  void monitor_connection(uint32_t now);
  bool periodic_probe_{};  // Zigbee task or stack lock
  std::atomic<bool> health_reply_{false};
  bool health_waiting_{};
  uint8_t health_failures_{};
  uint32_t last_health_probe_ms_{};
  uintptr_t probe_generation_{};
  std::atomic<bool> force_rejoin_{false};
  bool load_join_channel();
  bool store_join_channel(uint8_t channel);
  uint8_t join_channel_{};
  bool channel_loaded_{};
  // Pairing survives a reset until a fresh network association succeeds.
  enum class PairPhase : uint8_t { NONE, RESET, SEARCH };
  bool store_pair_phase(PairPhase phase);
  PairPhase pair_phase_{PairPhase::NONE};
  bool already_rebooted_for_join_{};
  uint8_t join_timeouts_{};
  uint32_t stop_requested_ms_{}, join_watch_ms_{};
  std::atomic<bool> association_missing_{false};
  static constexpr size_t MAX_CHILDREN = 10;
  using ChildAddresses = std::array<uint16_t, MAX_CHILDREN>;
  // ZCL octet string: length, child count, other neighbours, relay total,
  // time of last observed increment, and at most ten short child addresses.
  using MeshSnapshot = std::array<uint8_t, 1 + 11 + 2 * MAX_CHILDREN>;
  void publish_mesh(ChildAddresses &children, size_t count, uint16_t neighbors);
  MeshSnapshot published_mesh_{};
  uint32_t relay_total_{}, last_relay_time_{};
  bool publish_temperature();

  std::atomic<State> state_{State::OFF};
  std::atomic<bool> steering_{false};
  std::atomic<bool> joined_{false};
  std::atomic<unsigned> retry_mode_{0};

  uint32_t last_sample_ms_{}, retry_ms_{}, retry_join_ms_{};
  uint32_t next_temperature_ms_{};
  temperature_sensor_handle_t temperature_sensor_{};
  std::map<uint64_t, Peer> peers_;
  struct Report {
    int date{};
    std::string body;
  };
  std::deque<Report> reports_;

  uint32_t last_start_ms_{};
  bool started_before_{};
  bool pairing_pending_{};

  uint32_t relayed_unicast_{};
  uint16_t last_relayed_{};
  bool diagnostic_baseline_valid_{};
};
}  // namespace esphome::snifzig_router
