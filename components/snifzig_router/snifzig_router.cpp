#include "snifzig_router.h"
#include <cstdio>
#include "esp_attr.h"
#include "esp_system.h"
#include "esphome/core/application.h"
#include "ezbee/zha.h"
#include "ezbee/zcl/cluster/basic_desc.h"
#include "ezbee/zcl/cluster/identify_desc.h"
#include "ezbee/zcl/cluster/on_off_desc.h"
#include "ezbee/zcl/zcl_desc.h"
#include "ezbee/mac.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"

namespace esphome::snifzig_router {
static constexpr uint32_t MINUTE = 60000, DAY = 1440 * MINUTE;
static constexpr const char *TAG = "snifzig";
static Router *router;
static RTC_NOINIT_ATTR uint32_t recovery_marker;
static constexpr uint32_t RECOVERY_MAGIC = 0x534E4946;

bool Router::take_recovery_boot() {
  const bool pending = esp_reset_reason() == ESP_RST_SW && recovery_marker == RECOVERY_MAGIC;
  recovery_marker = 0;
  return pending;
}

void Router::reboot_for_recovery() {
  recovery_marker = RECOVERY_MAGIC;
  App.safe_reboot();
}
static constexpr uint8_t WIFI_ENDPOINT = 2;

void Router::setup() {
  router = this;
  opened_ms_ = last_sample_ms_ = millis();
}

void Router::start() {
  if (state_ != State::OFF || (started_before_ && uint32_t(millis() - last_start_ms_) < 5000)) return;
  started_before_ = true;
  last_start_ms_ = millis();
  state_ = State::STARTING;
  retry_mode_ = 0;
  last_rx_ = last_tx_ = last_failed_ = 0;
  if (xTaskCreate(task, "zigbee_router", 6144, this, 5, nullptr) != pdPASS) {
    ESP_LOGW(TAG, "Sem recursos para arrancar Zigbee. Nova tentativa em 5 s");
    state_ = State::OFF;
  }
}

bool Router::setup_network() {
  auto device = ezb_af_create_device_desc();
  ezb_af_ep_config_t config{};
  config.ep_id = 1;
  config.app_profile_id = EZB_AF_HA_PROFILE_ID;
  config.app_device_id = EZB_ZHA_RANGE_EXTENDER_DEVICE_ID;
  auto ep = ezb_af_create_endpoint_desc(&config);
  ezb_zcl_basic_cluster_config_t basic{};
  basic.zcl_version = EZB_ZCL_BASIC_ZCL_VERSION_DEFAULT_VALUE;
  basic.power_source = 1;  // Mains, single phase
  auto cluster = ezb_zcl_basic_create_cluster_desc(&basic, EZB_ZCL_CLUSTER_SERVER);
  ezb_zcl_identify_cluster_config_t identify{};
  auto ident = ezb_zcl_identify_create_cluster_desc(&identify, EZB_ZCL_CLUSTER_SERVER);
  static const uint8_t model[] = {7,'S','n','i','f','z','i','g'};
  static const uint8_t maker[] = {9,'l','b','a','r','r','e','i','r','o'};
  config.ep_id = WIFI_ENDPOINT;
  config.app_device_id = EZB_ZHA_ON_OFF_OUTPUT_DEVICE_ID;
  auto wifi_ep = ezb_af_create_endpoint_desc(&config);
  ezb_zcl_on_off_cluster_config_t maintenance_config{};
  auto maintenance = ezb_zcl_on_off_create_cluster_desc(&maintenance_config, EZB_ZCL_CLUSTER_SERVER);
  if (!device || !ep || !cluster || !ident || !wifi_ep || !maintenance) return false;
  return ezb_zcl_basic_cluster_desc_add_attr(cluster, EZB_ZCL_ATTR_BASIC_MODEL_IDENTIFIER_ID, model) == EZB_ERR_NONE &&
         ezb_zcl_basic_cluster_desc_add_attr(cluster, EZB_ZCL_ATTR_BASIC_MANUFACTURER_NAME_ID, maker) == EZB_ERR_NONE &&
         ezb_af_endpoint_add_cluster_desc(ep, cluster) == EZB_ERR_NONE &&
         ezb_af_endpoint_add_cluster_desc(ep, ident) == EZB_ERR_NONE &&
         ezb_af_endpoint_add_cluster_desc(wifi_ep, maintenance) == EZB_ERR_NONE &&
         ezb_af_device_add_endpoint_desc(device, ep) == EZB_ERR_NONE &&
         ezb_af_device_add_endpoint_desc(device, wifi_ep) == EZB_ERR_NONE &&
         ezb_af_device_desc_register(device) == EZB_ERR_NONE;
}

void Router::task(void *arg) {
  auto *self = static_cast<Router *>(arg);
  esp_zigbee_config_t cfg{};
  cfg.platform_config.storage_partition_name = "nvs";
  cfg.platform_config.radio_config.radio_mode = ESP_ZIGBEE_RADIO_MODE_NATIVE;
  cfg.device_config.device_type = EZB_NWK_DEVICE_TYPE_ROUTER;
  cfg.device_config.zczr_config.max_children = 10;
  bool clean = true;
  if (esp_zigbee_init(&cfg) == ESP_OK) {
    ezb_bdb_set_router_rejoin_required(true);
    ezb_aps_secur_enable_distributed_security(false);
    // Search every 2.4 GHz Zigbee channel, including networks on 11 and 25.
    const auto primary = ezb_bdb_set_primary_channel_set(0x07FFF800u);
    const auto secondary = ezb_bdb_set_secondary_channel_set(0);
    if (primary != EZB_ERR_NONE || secondary != EZB_ERR_NONE)
      ESP_LOGE(TAG, "Falha na seleção de canais Zigbee: %d / %d", int(primary), int(secondary));
    if (primary == EZB_ERR_NONE && secondary == EZB_ERR_NONE &&
        ezb_app_signal_add_handler(signal) == EZB_ERR_NONE &&
        self->setup_network() && esp_zigbee_start(false) == ESP_OK) {
      self->state_ = State::RUNNING;
      esp_zigbee_launch_mainloop();
      if (self->state_ != State::STOPPING) ESP_LOGW(TAG, "Loop Zigbee terminou inesperadamente");
    }
    clean = esp_zigbee_deinit() == ESP_OK;
  } else {
    ESP_LOGW(TAG, "Falha ao iniciar Zigbee");
    clean = false;
  }
  self->joined_ = false;
  self->state_ = clean ? State::OFF : State::ERROR;
  if (!clean) ESP_LOGE(TAG, "Zigbee initialization or shutdown failed");
  vTaskDelete(nullptr);
}

bool Router::signal(const ezb_app_signal_t *event) {
  const auto type = ezb_app_signal_get_type(event);
  if (type == EZB_ZDO_SIGNAL_SKIP_STARTUP) {
    if (ezb_bdb_start_top_level_commissioning(EZB_BDB_MODE_INITIALIZATION) != EZB_ERR_NONE)
      router->retry_mode_ = EZB_BDB_MODE_INITIALIZATION;
  } else if (type == EZB_BDB_SIGNAL_DEVICE_FIRST_START || type == EZB_BDB_SIGNAL_DEVICE_REBOOT ||
             type == EZB_BDB_SIGNAL_STEERING) {
    auto status = *static_cast<const ezb_bdb_comm_status_t *>(ezb_app_signal_get_params(event));
    ESP_LOGI(TAG, "Zigbee %s: estado 0x%02x", ezb_app_signal_to_string(type), unsigned(status));
    if (status != EZB_BDB_STATUS_SUCCESS) {
      router->retry_mode_ = type == EZB_BDB_SIGNAL_STEERING ? EZB_BDB_MODE_NETWORK_STEERING : EZB_BDB_MODE_INITIALIZATION;
    } else if (type != EZB_BDB_SIGNAL_STEERING && ezb_bdb_is_factory_new()) {
      if (ezb_bdb_start_top_level_commissioning(EZB_BDB_MODE_NETWORK_STEERING) != EZB_ERR_NONE)
        router->retry_mode_ = EZB_BDB_MODE_NETWORK_STEERING;
    } else {
      router->joined_ = true;
      router->retry_mode_ = 0;
    }
  } else if (type == EZB_ZDO_SIGNAL_LEAVE) {
    router->joined_ = false;
    auto *leave = static_cast<const ezb_zdo_signal_leave_params_t *>(ezb_app_signal_get_params(event));
    if (leave && leave->leave_type == EZB_ZDO_LEAVE_TYPE_RESET) esp_zigbee_factory_reset();
  }
  return true;
}

bool Router::try_pair() {
  if (state_ != State::RUNNING || !esp_zigbee_lock_acquire(0)) return false;
  ESP_LOGI(TAG, "BOOT: a iniciar novo emparelhamento Zigbee");
  if (ezb_bdb_is_factory_new()) {
    retry_mode_ = EZB_BDB_MODE_NETWORK_STEERING;
    retry_join_ms_ = millis() - 10000;
  } else {
    esp_zigbee_factory_reset();
  }
  esp_zigbee_lock_release();
  return true;
}

bool Router::stop() {
  if (stopped()) return true;
  if (state_ != State::RUNNING) return false;
  if (esp_zigbee_lock_acquire(pdMS_TO_TICKS(50))) {
    read_traffic();
    esp_zigbee_lock_release();
  }
  state_ = State::STOPPING;
  if (esp_zigbee_stop() == ESP_OK) return true;
  state_ = State::RUNNING;
  return false;
}

void Router::read_traffic() {
  ezb_mac_counters_t c{};
  if (ezb_mac_get_counters(&c) != EZB_ERR_NONE) return;
  uint32_t rx = c.rx_unicast + c.rx_broadcast;
  uint32_t tx = c.tx_unicast + c.tx_broadcast;
  rx_ += uint32_t(rx - last_rx_);
  tx_ += uint32_t(tx - last_tx_);
  failed_ += uint32_t(c.tx_unicast_fail - last_failed_);
  last_rx_ = rx;
  last_tx_ = tx;
  last_failed_ = c.tx_unicast_fail;
  have_traffic_ = true;
}

void Router::sample() {
  ++sequence_;
  if (!joined_ || !esp_zigbee_lock_acquire(pdMS_TO_TICKS(25))) { ++missed_; return; }
  read_traffic();
  ezb_nwk_info_iterator_t it = EZB_NWK_INFO_ITERATOR_INIT;
  ezb_nwk_neighbor_info_t info{};
  ezb_err_t result;
  do {
    result = ezb_nwk_get_next_neighbor(&it, &info);
    if (result != EZB_ERR_NONE) break;
    const uint64_t ieee = info.ieee_addr.u64;
    if (!ieee || ieee == UINT64_MAX) continue;
    if (!peers_.count(ieee) && peers_.size() >= 96) { ++overflow_; continue; }
    auto &p = peers_[ieee];
    if (!p.signal_samples) p.first_sample = sequence_;
    if (!p.signal_samples || p.last_sample + 1 != sequence_) ++p.episodes;
    p.address = info.short_addr;
    p.last_sample = sequence_;
    if (info.relationship == EZB_NWK_RELATIONSHIP_CHILD) ++p.child_samples;
    else ++p.other_samples;
    p.rssi_sum += info.rssi;
    p.lqi_sum += info.lqi;
    if (info.lqi < p.min_lqi) p.min_lqi = info.lqi;
    ++p.signal_samples;
  } while (it != EZB_NWK_INFO_ITERATOR_EOT);
  esp_zigbee_lock_release();
  if (result != EZB_ERR_NONE && result != EZB_ERR_NOT_FOUND) ++missed_;
}

void Router::loop() {
  const auto now = millis();
  if (state_ == State::ERROR) {
    ESP_LOGE(TAG, "Estado do rádio incerto. A reiniciar para recuperar");
    reboot_for_recovery();
    return;
  }
  if (pairing_pending_ && try_pair()) pairing_pending_ = false;
  if (state_ == State::RUNNING && retry_mode_ && now - retry_join_ms_ >= 10000 &&
      esp_zigbee_lock_acquire(pdMS_TO_TICKS(20))) {
    retry_join_ms_ = now;
    auto mode = retry_mode_.exchange(0);
    if (mode && ezb_bdb_start_top_level_commissioning(static_cast<ezb_bdb_comm_mode_mask_t>(mode)) != EZB_ERR_NONE) {
      retry_mode_ = mode;
      ESP_LOGW(TAG, "Pedido Zigbee recusado. Nova tentativa em 10 s");
    }
    esp_zigbee_lock_release();
  }
  if (now - last_sample_ms_ >= MINUTE) {
    last_sample_ms_ = now;
    if (state_ == State::RUNNING) sample();
    else { ++sequence_; ++missed_; }
  }
  freeze_report();
}

bool Router::take_wifi_request() {
  if (state_ != State::RUNNING || !joined_ || !esp_zigbee_lock_acquire(0)) return false;
  auto attr = ezb_zcl_get_attr_desc(WIFI_ENDPOINT, EZB_ZCL_CLUSTER_ID_ON_OFF, EZB_ZCL_CLUSTER_SERVER,
                                    EZB_ZCL_ATTR_ON_OFF_ON_OFF_ID, EZB_ZCL_STD_MANUF_CODE);
  uint8_t on = 0;
  bool requested = attr && ezb_zcl_attr_desc_get_value(attr, &on) == EZB_ERR_NONE && on;
  if (requested) {
    on = 0;
    ezb_zcl_set_attr_value(WIFI_ENDPOINT, EZB_ZCL_CLUSTER_ID_ON_OFF, EZB_ZCL_CLUSTER_SERVER,
                           EZB_ZCL_ATTR_ON_OFF_ON_OFF_ID, EZB_ZCL_STD_MANUF_CODE, &on, false);
  }
  esp_zigbee_lock_release();
  return requested;
}

bool Router::report_due() const {
  return has_page() && uint32_t(millis() - retry_ms_) >= 60 * MINUTE;
}

void Router::append_line(const std::string &line) {
  auto &pages = reports_.back();
  if (pages.empty() || pages.back().size() + line.size() > 3500)
    pages.push_back("Snifzig #" + std::to_string(report_no_) + " / parte " + std::to_string(pages.size()+1) + "\n");
  pages.back() += line;
}

void Router::freeze_report() {
  if (uint32_t(millis() - opened_ms_) < DAY) return;
  ++report_no_;
  if (reports_.size() == 2) {
    ++dropped_reports_;
    ESP_LOGW(TAG, "Fila de dois relatórios cheia. Período diário omitido");
  } else {
    if (reports_.empty()) retry_ms_ = millis() - 60 * MINUTE;
    reports_.emplace_back();
    char line[256];
    snprintf(line, sizeof(line), "Janela: %lu min | leituras: %lu | minutos sem leitura completa: %lu\n",
             (unsigned long)((millis()-opened_ms_)/MINUTE), (unsigned long)sequence_, (unsigned long)missed_);
    append_line(line);
    if (have_traffic_) {
      snprintf(line, sizeof(line), "Tramas MAC RX %llu | pedidos TX %llu | falhas TX unicast %llu (inclui tráfego próprio)\n",
               (unsigned long long)rx_, (unsigned long long)tx_, (unsigned long long)failed_);
      append_line(line);
    } else append_line("Contadores MAC indisponíveis nesta janela.\n");
    for (const auto &[ieee, p] : peers_) {
      snprintf(line, sizeof(line), "%016llX (%04X) | filho ~%lu min | outro vizinho ~%lu min | períodos %lu | primeiro/último min %lu/%lu | LQI méd/mín %lu/%u | RSSI méd %ld dBm\n",
        (unsigned long long)ieee, p.address, (unsigned long)p.child_samples, (unsigned long)p.other_samples,
        (unsigned long)p.episodes, (unsigned long)p.first_sample, (unsigned long)p.last_sample, (unsigned long)(p.lqi_sum/p.signal_samples), p.min_lqi, (long)(p.rssi_sum/(int32_t)p.signal_samples));
      append_line(line);
    }
    if (overflow_) append_line("Limite de 96 dispositivos atingido; há observações omitidas.\n");
    if (dropped_reports_) {
      append_line("Períodos anteriores omitidos por falta de espaço: " + std::to_string(dropped_reports_) + "\n");
      dropped_reports_ = 0;
    }
  }
  peers_.clear();
  rx_ = tx_ = failed_ = missed_ = sequence_ = overflow_ = 0;
  have_traffic_ = false;
  opened_ms_ = millis();
}

void Router::accepted() {
  if (reports_.empty()) return;
  reports_.front().pop_front();
  if (reports_.front().empty()) reports_.pop_front();
}

void Router::defer_retry() { retry_ms_ = millis(); }
}  // namespace esphome::snifzig_router
