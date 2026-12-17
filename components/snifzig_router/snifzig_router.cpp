#include "snifzig_router.h"

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <vector>

#include "esp_attr.h"
#include "esp_sntp.h"
#include "ezbee/zcl/cluster/time.h"
#include "esp_system.h"
#include "esphome/core/application.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"
#include "ezbee/diag.h"
#include "ezbee/mac.h"
#include "ezbee/nwk.h"
#include "ezbee/zha.h"
#include "ezbee/zcl/cluster/basic_desc.h"
#include "ezbee/zcl/cluster/identify_desc.h"
#include "ezbee/zcl/cluster/on_off_desc.h"
#include "ezbee/zcl/zcl_desc.h"

namespace esphome::snifzig_router {
static constexpr uint32_t MINUTE = 60000;
static constexpr const char *TAG = "snifzig";
static constexpr size_t MAX_PEERS = 96;
static constexpr size_t MAX_ROUTES = 96;
static constexpr size_t MAX_REPORT_PAGE = 3200;
static constexpr uint8_t WIFI_ENDPOINT = 2;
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
  diagnostic_baseline_valid_ = false;
  if (xTaskCreate(task, "zigbee_router", 6144, this, 5, nullptr) != pdPASS) {
    ESP_LOGW(TAG, "Sem recursos para arrancar Zigbee. Nova tentativa em 5 s");
    state_ = State::OFF;
  }
}

void Router::request_time_sync() {
  esp_sntp_restart();
}

bool Router::close_today(const ESPTime &now, int &scheduled, int delivered) {
  if (!now.is_valid() || now.hour < 12) return false;
  const int today = now.year * 10000 + now.month * 100 + now.day_of_month;
  if (today <= scheduled || today <= delivered) return false;
  scheduled = today;
  freeze_report(today);
  return true;
}

static uint32_t device_zcl_time() {
  constexpr time_t zigbee_epoch = 946684800;
  const time_t now = std::time(nullptr);
  return now < zigbee_epoch ? UINT32_MAX : static_cast<uint32_t>(now - zigbee_epoch);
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
  basic.power_source = 1;
  auto cluster = ezb_zcl_basic_create_cluster_desc(&basic, EZB_ZCL_CLUSTER_SERVER);
  ezb_zcl_identify_cluster_config_t identify{};
  auto ident = ezb_zcl_identify_create_cluster_desc(&identify, EZB_ZCL_CLUSTER_SERVER);
  static const uint8_t model[] = {7, 'S', 'n', 'i', 'f', 'z', 'i', 'g'};
  static const uint8_t maker[] = {9, 'l', 'b', 'a', 'r', 'r', 'e', 'i', 'r', 'o'};
  ezb_zcl_time_cluster_config_t clock_config{};
  clock_config.time = device_zcl_time();
  clock_config.time_status = clock_config.time == UINT32_MAX ? 0 : EZB_ZCL_TIME_TIME_STATUS_MASTER;
  auto clock = ezb_zcl_time_create_cluster_desc(&clock_config, EZB_ZCL_CLUSTER_SERVER);
  if (!device || !ep || !cluster || !ident || !clock) return false;

  ezb_zha_mains_power_outlet_config_t wifi_config = EZB_ZHA_MAINS_POWER_OUTLET_CONFIG();
  auto wifi_ep = ezb_zha_create_mains_power_outlet(WIFI_ENDPOINT, &wifi_config);
  if (!wifi_ep) return false;

  ezb_zcl_basic_cluster_desc_add_attr(cluster, EZB_ZCL_ATTR_BASIC_MODEL_IDENTIFIER_ID, model);
  ezb_zcl_basic_cluster_desc_add_attr(cluster, EZB_ZCL_ATTR_BASIC_MANUFACTURER_NAME_ID, maker);
  return ezb_af_endpoint_add_cluster_desc(ep, cluster) == EZB_ERR_NONE &&
         ezb_af_endpoint_add_cluster_desc(ep, clock) == EZB_ERR_NONE &&
         ezb_af_endpoint_add_cluster_desc(ep, ident) == EZB_ERR_NONE &&
         ezb_af_device_add_endpoint_desc(device, ep) == EZB_ERR_NONE &&
         ezb_af_device_add_endpoint_desc(device, wifi_ep) == EZB_ERR_NONE &&
         ezb_af_device_desc_register(device) == EZB_ERR_NONE &&
         ezb_zcl_time_server_interface_register(1, {device_zcl_time, [](uint32_t) {}}) == EZB_ERR_NONE;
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
    if (ezb_app_signal_add_handler(signal) == EZB_ERR_NONE &&
        self->setup_network() && esp_zigbee_start(false) == ESP_OK) {
      self->state_ = State::RUNNING;
      self->diagnostic_baseline_valid_ = false;
      self->read_diagnostics();
      esp_zigbee_launch_mainloop();
      if (self->state_ != State::STOPPING) ESP_LOGW(TAG, "Loop Zigbee terminou inesperadamente");
    }
    clean = esp_zigbee_deinit() == ESP_OK;
  } else {
    ESP_LOGW(TAG, "Falha ao iniciar Zigbee");
    clean = false;
  }

  self->steering_ = false;
  self->joined_ = false;
  self->diagnostic_baseline_valid_ = false;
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
    router->steering_ = false;
    if (status != EZB_BDB_STATUS_SUCCESS) {
      router->retry_mode_ = type == EZB_BDB_SIGNAL_STEERING ? EZB_BDB_MODE_NETWORK_STEERING
                                                            : EZB_BDB_MODE_INITIALIZATION;
    } else if (type != EZB_BDB_SIGNAL_STEERING && ezb_bdb_is_factory_new()) {
      router->steering_ = ezb_bdb_start_top_level_commissioning(EZB_BDB_MODE_NETWORK_STEERING) == EZB_ERR_NONE;
      if (!router->steering_) router->retry_mode_ = EZB_BDB_MODE_NETWORK_STEERING;
    } else {
      router->joined_ = true;
      router->retry_mode_ = 0;
    }
  } else if (type == EZB_ZDO_SIGNAL_LEAVE) {
    router->steering_ = false;
    router->joined_ = false;
    auto *leave = static_cast<const ezb_zdo_signal_leave_params_t *>(ezb_app_signal_get_params(event));
    if (leave && leave->leave_type == EZB_ZDO_LEAVE_TYPE_RESET) esp_zigbee_factory_reset();
  }
  return true;
}

bool Router::try_pair() {
  if (state_ != State::RUNNING || !esp_zigbee_lock_acquire(0)) return false;
  ESP_LOGI(TAG, "BOOT: a iniciar novo emparelhamento Zigbee");
  if (joined_) ezb_bdb_reset_via_local_action();
  else esp_zigbee_factory_reset();
  esp_zigbee_lock_release();
  return true;
}

bool Router::stop() {
  if (stopped()) return true;
  if (state_ != State::RUNNING) return false;
  if (esp_zigbee_lock_acquire(pdMS_TO_TICKS(50))) {
    read_traffic();
    read_diagnostics();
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
  const uint32_t rx = c.rx_unicast + c.rx_broadcast;
  const uint32_t tx = c.tx_unicast + c.tx_broadcast;
  rx_ += uint32_t(rx - last_rx_);
  tx_ += uint32_t(tx - last_tx_);
  failed_ += uint32_t(c.tx_unicast_fail - last_failed_);
  last_rx_ = rx;
  last_tx_ = tx;
  last_failed_ = c.tx_unicast_fail;
  have_traffic_ = true;
}

void Router::read_diagnostics() {
  auto update = [this](ezb_diag_counter_type_t type, uint16_t &last, uint32_t &total) {
    const uint16_t current = ezb_diag_get_counter(type);
    if (diagnostic_baseline_valid_) total += static_cast<uint16_t>(current - last);
    last = current;
  };

  update(EZB_DIAG_COUNTER_RELAYED_UNICAST, diagnostic_snapshot_.relayed_unicast,
         diagnostics_.relayed_unicast);
  update(EZB_DIAG_COUNTER_APS_RX_UNICAST, diagnostic_snapshot_.aps_rx_unicast,
         diagnostics_.aps_rx_unicast);
  update(EZB_DIAG_COUNTER_APS_TX_UNICAST_SUCCESS, diagnostic_snapshot_.aps_tx_success,
         diagnostics_.aps_tx_success);
  update(EZB_DIAG_COUNTER_APS_TX_UNICAST_RETRY, diagnostic_snapshot_.aps_tx_retry,
         diagnostics_.aps_tx_retry);
  update(EZB_DIAG_COUNTER_APS_TX_UNICAST_FAIL, diagnostic_snapshot_.aps_tx_fail,
         diagnostics_.aps_tx_fail);
  update(EZB_DIAG_COUNTER_ROUTE_DISCOVERY_INITIATED, diagnostic_snapshot_.route_discovery,
         diagnostics_.route_discovery);
  update(EZB_DIAG_COUNTER_NEIGHBOR_ADDED, diagnostic_snapshot_.neighbor_added,
         diagnostics_.neighbor_added);
  update(EZB_DIAG_COUNTER_NEIGHBOR_REMOVED, diagnostic_snapshot_.neighbor_removed,
         diagnostics_.neighbor_removed);
  update(EZB_DIAG_COUNTER_NEIGHBOR_STALE, diagnostic_snapshot_.neighbor_stale,
         diagnostics_.neighbor_stale);
  update(EZB_DIAG_COUNTER_JOIN_INDICATION, diagnostic_snapshot_.join_indication,
         diagnostics_.join_indication);
  update(EZB_DIAG_COUNTER_CHILD_REMOVED, diagnostic_snapshot_.child_removed,
         diagnostics_.child_removed);
  update(EZB_DIAG_COUNTER_NWK_FRAME_COUNTER_FAILURE, diagnostic_snapshot_.nwk_frame_counter_fail,
         diagnostics_.nwk_frame_counter_fail);
  update(EZB_DIAG_COUNTER_APS_FRAME_COUNTER_FAILURE, diagnostic_snapshot_.aps_frame_counter_fail,
         diagnostics_.aps_frame_counter_fail);
  update(EZB_DIAG_COUNTER_NWK_DECRYPTION_FAILURE, diagnostic_snapshot_.nwk_decryption_fail,
         diagnostics_.nwk_decryption_fail);
  update(EZB_DIAG_COUNTER_APS_DECRYPTION_FAILURE, diagnostic_snapshot_.aps_decryption_fail,
         diagnostics_.aps_decryption_fail);
  update(EZB_DIAG_COUNTER_BUFFER_ALLOC_FAILURE, diagnostic_snapshot_.buffer_alloc_fail,
         diagnostics_.buffer_alloc_fail);
  update(EZB_DIAG_COUNTER_PKT_VALIDATION_FAILURE, diagnostic_snapshot_.packet_validation_fail,
         diagnostics_.packet_validation_fail);

  diagnostic_baseline_valid_ = true;
}

void Router::sample() {
  ++sequence_;
  if (!joined_ || !esp_zigbee_lock_acquire(pdMS_TO_TICKS(25))) {
    ++missed_;
    return;
  }

  read_traffic();
  read_diagnostics();

  ezb_nwk_info_iterator_t it = EZB_NWK_INFO_ITERATOR_INIT;
  ezb_nwk_neighbor_info_t info{};
  ezb_err_t result;
  do {
    result = ezb_nwk_get_next_neighbor(&it, &info);
    if (result != EZB_ERR_NONE) break;

    const uint64_t ieee = info.ieee_addr.u64;
    if (!ieee || ieee == UINT64_MAX) continue;
    if (!peers_.count(ieee) && peers_.size() >= MAX_PEERS) {
      ++overflow_;
      continue;
    }

    auto &p = peers_[ieee];
    if (!p.observations) p.first_sample = sequence_;
    if (!p.observations || p.last_sample + 1 != sequence_) ++p.episodes;

    p.address = info.short_addr;
    p.device_type = info.device_type;
    p.depth = info.depth;
    p.rx_on_when_idle = info.rx_on_when_idle;
    p.outgoing_cost = info.outgoing_cost;
    p.last_relationship = info.relationship;
    p.last_sample = sequence_;
    ++p.observations;

    switch (info.relationship) {
      case EZB_NWK_RELATIONSHIP_CHILD:
        ++p.child_samples;
        break;
      case EZB_NWK_RELATIONSHIP_PARENT:
        ++p.parent_samples;
        break;
      case EZB_NWK_RELATIONSHIP_SIBLING:
        ++p.sibling_samples;
        break;
      default:
        ++p.other_samples;
        break;
    }

    // Zero LQI and positive RSSI values are invalid/sentinel readings; do not
    // let them corrupt averages or minimums.
    if (info.lqi > 0) {
      p.lqi_sum += info.lqi;
      ++p.lqi_samples;
      if (info.lqi < p.min_lqi) p.min_lqi = info.lqi;
      if (info.lqi > p.max_lqi) p.max_lqi = info.lqi;
    }
    if (info.rssi <= 0 && info.rssi >= -100) {
      p.rssi_sum += info.rssi;
      ++p.rssi_samples;
    }
  } while (it != EZB_NWK_INFO_ITERATOR_EOT);

  if (result != EZB_ERR_NONE && result != EZB_ERR_NOT_FOUND) ++missed_;

  ezb_nwk_info_iterator_t route_it = EZB_NWK_INFO_ITERATOR_INIT;
  ezb_nwk_route_info_t route{};
  do {
    result = ezb_nwk_get_next_route(&route_it, &route);
    if (result != EZB_ERR_NONE) break;

    const uint32_t key = (uint32_t(route.dest_addr) << 16) | route.next_hop_addr;
    if (!routes_.count(key) && routes_.size() >= MAX_ROUTES) {
      ++route_overflow_;
      continue;
    }
    auto &entry = routes_[key];
    ++entry.samples;
    entry.last_status = route.flags.status;
    entry.last_expiry = route.expiry;
    if (route.flags.status == EZB_NWK_ROUTE_STATE_ACTIVE) ++entry.active_samples;
  } while (route_it != EZB_NWK_INFO_ITERATOR_EOT);

  if (result != EZB_ERR_NONE && result != EZB_ERR_NOT_FOUND) ++missed_;
  esp_zigbee_lock_release();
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
    } else if (mode == EZB_BDB_MODE_NETWORK_STEERING) {
      steering_ = true;
    }
    esp_zigbee_lock_release();
  }

  if (now - last_sample_ms_ >= MINUTE) {
    last_sample_ms_ = now;
    if (state_ == State::RUNNING) sample();
    else {
      ++sequence_;
      ++missed_;
    }
  }
}

bool Router::take_wifi_request() {
  if (state_ != State::RUNNING || !joined_ || !esp_zigbee_lock_acquire(0)) return false;
  auto attr = ezb_zcl_get_attr_desc(WIFI_ENDPOINT, EZB_ZCL_CLUSTER_ID_ON_OFF, EZB_ZCL_CLUSTER_SERVER,
                                    EZB_ZCL_ATTR_ON_OFF_ON_OFF_ID, EZB_ZCL_STD_MANUF_CODE);
  uint8_t on = 0;
  const bool requested = attr && ezb_zcl_attr_desc_get_value(attr, &on) == EZB_ERR_NONE && on;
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
  auto &pages = reports_.back().pages;
  if (pages.empty() || pages.back().size() + line.size() > MAX_REPORT_PAGE) {
    pages.push_back("SNIFZIG | RELATÓRIO DIÁRIO #" + std::to_string(report_no_) +
                    "\nParte " + std::to_string(pages.size() + 1) + "\n\n");
  }
  pages.back() += line;
}

void Router::freeze_report(int date) {
  // Take one final counter snapshot immediately before closing the period.
  if (state_ == State::RUNNING && esp_zigbee_lock_acquire(pdMS_TO_TICKS(50))) {
    read_traffic();
    read_diagnostics();
    esp_zigbee_lock_release();
  }

  const uint32_t elapsed_ms = uint32_t(millis() - opened_ms_);
  const uint32_t window_minutes = elapsed_ms / MINUTE;
  const uint32_t valid_reads = sequence_ >= missed_ ? sequence_ - missed_ : 0;
  const uint32_t read_percent = sequence_ ? (valid_reads * 100U) / sequence_ : 0;

  ++report_no_;
  if (reports_.size() == 2) {
    ++dropped_reports_;
    ESP_LOGW(TAG, "Fila de dois relatórios cheia. Período diário omitido");
  } else {
    if (reports_.empty()) retry_ms_ = millis();
    reports_.emplace_back();
    reports_.back().date = date;

    char line[512];
    const time_t end_epoch = std::time(nullptr);
    if (end_epoch >= 1577836800) {
      const time_t start_epoch = end_epoch - static_cast<time_t>(elapsed_ms / 1000U);
      struct tm start_tm{}, end_tm{};
      localtime_r(&start_epoch, &start_tm);
      localtime_r(&end_epoch, &end_tm);
      char start_text[24]{}, end_text[24]{};
      strftime(start_text, sizeof(start_text), "%d/%m %H:%M", &start_tm);
      strftime(end_text, sizeof(end_text), "%d/%m %H:%M", &end_tm);
      snprintf(line, sizeof(line), "Período: %s → %s | %lu min\n",
               start_text, end_text, static_cast<unsigned long>(window_minutes));
    } else {
      snprintf(line, sizeof(line), "Período: relógio ainda sem sincronização | %lu min\n",
               static_cast<unsigned long>(window_minutes));
    }
    append_line("RESUMO\n");
    append_line(line);
    snprintf(line, sizeof(line), "Recolha: %lu/%lu leituras completas (%lu%%) | %lu sem leitura completa\n",
             static_cast<unsigned long>(valid_reads), static_cast<unsigned long>(sequence_),
             static_cast<unsigned long>(read_percent), static_cast<unsigned long>(missed_));
    append_line(line);

    uint32_t child_count = 0, router_count = 0, end_device_count = 0, other_count = 0;
    for (const auto &[ieee, p] : peers_) {
      if (p.child_samples) ++child_count;
      else if (p.device_type == EZB_NWK_DEVICE_TYPE_ROUTER) ++router_count;
      else if (p.device_type == EZB_NWK_DEVICE_TYPE_END_DEVICE) ++end_device_count;
      else ++other_count;
    }
    snprintf(line, sizeof(line), "Equipamentos observados: %u filhos | %u routers vizinhos | %u end devices vizinhos | %u outros\n",
             static_cast<unsigned>(child_count), static_cast<unsigned>(router_count),
             static_cast<unsigned>(end_device_count), static_cast<unsigned>(other_count));
    append_line(line);

    append_line("\nENCAMINHAMENTO E TRÁFEGO\n");
    snprintf(line, sizeof(line), "Unicast encaminhado pelo Snifzig: %lu tramas\n",
             static_cast<unsigned long>(diagnostics_.relayed_unicast));
    append_line(line);
    snprintf(line, sizeof(line), "APS unicast: recebidas %lu | enviadas OK %lu | retries %lu | falhadas %lu\n",
             static_cast<unsigned long>(diagnostics_.aps_rx_unicast),
             static_cast<unsigned long>(diagnostics_.aps_tx_success),
             static_cast<unsigned long>(diagnostics_.aps_tx_retry),
             static_cast<unsigned long>(diagnostics_.aps_tx_fail));
    append_line(line);
    if (have_traffic_) {
      snprintf(line, sizeof(line), "MAC: RX %llu | pedidos TX %llu | falhas TX unicast %llu\n",
               static_cast<unsigned long long>(rx_), static_cast<unsigned long long>(tx_),
               static_cast<unsigned long long>(failed_));
      append_line(line);
    } else {
      append_line("Contadores MAC indisponíveis nesta janela.\n");
    }
    append_line("Os contadores APS/MAC são globais; não identificam o destino de cada falha.\n");

    append_line("\nESTABILIDADE DA MALHA\n");
    snprintf(line, sizeof(line), "Entradas/reentradas através do Snifzig: %lu | filhos removidos: %lu\n",
             static_cast<unsigned long>(diagnostics_.join_indication),
             static_cast<unsigned long>(diagnostics_.child_removed));
    append_line(line);
    snprintf(line, sizeof(line), "Vizinhos: adicionados %lu | removidos %lu | marcados obsoletos %lu\n",
             static_cast<unsigned long>(diagnostics_.neighbor_added),
             static_cast<unsigned long>(diagnostics_.neighbor_removed),
             static_cast<unsigned long>(diagnostics_.neighbor_stale));
    append_line(line);
    snprintf(line, sizeof(line), "Descobertas de rota iniciadas: %lu\n",
             static_cast<unsigned long>(diagnostics_.route_discovery));
    append_line(line);

    if (diagnostics_.nwk_frame_counter_fail || diagnostics_.aps_frame_counter_fail ||
        diagnostics_.nwk_decryption_fail || diagnostics_.aps_decryption_fail ||
        diagnostics_.buffer_alloc_fail || diagnostics_.packet_validation_fail) {
      snprintf(line, sizeof(line),
               "Erros stack: NWK frame-counter %lu | APS frame-counter %lu | NWK decrypt %lu | APS decrypt %lu | buffers %lu | validação %lu\n",
               static_cast<unsigned long>(diagnostics_.nwk_frame_counter_fail),
               static_cast<unsigned long>(diagnostics_.aps_frame_counter_fail),
               static_cast<unsigned long>(diagnostics_.nwk_decryption_fail),
               static_cast<unsigned long>(diagnostics_.aps_decryption_fail),
               static_cast<unsigned long>(diagnostics_.buffer_alloc_fail),
               static_cast<unsigned long>(diagnostics_.packet_validation_fail));
      append_line(line);
    } else {
      append_line("Erros de segurança/alocação/validação registados: 0\n");
    }

    std::vector<std::pair<uint64_t, const Peer *>> ordered_peers;
    ordered_peers.reserve(peers_.size());
    for (const auto &[ieee, p] : peers_) ordered_peers.emplace_back(ieee, &p);
    std::sort(ordered_peers.begin(), ordered_peers.end(), [](const auto &a, const auto &b) {
      if (a.second->child_samples != b.second->child_samples)
        return a.second->child_samples > b.second->child_samples;
      const uint32_t alqi = a.second->lqi_samples ? a.second->lqi_sum / a.second->lqi_samples : 0;
      const uint32_t blqi = b.second->lqi_samples ? b.second->lqi_sum / b.second->lqi_samples : 0;
      if (alqi != blqi) return alqi > blqi;
      return a.first < b.first;
    });

    auto role_name = [](uint8_t type) -> const char * {
      switch (type) {
        case EZB_NWK_DEVICE_TYPE_COORDINATOR: return "coordenador";
        case EZB_NWK_DEVICE_TYPE_ROUTER: return "router";
        case EZB_NWK_DEVICE_TYPE_END_DEVICE: return "end device";
        default: return "desconhecido";
      }
    };
    auto append_peer = [&](uint64_t ieee, const Peer &p, bool child) {
      char lqi_text[64]{}, rssi_text[32]{}, details[512]{};
      if (p.lqi_samples) {
        snprintf(lqi_text, sizeof(lqi_text), "%lu (mín %u / máx %u)",
                 static_cast<unsigned long>(p.lqi_sum / p.lqi_samples), p.min_lqi, p.max_lqi);
      } else {
        snprintf(lqi_text, sizeof(lqi_text), "sem amostras válidas");
      }
      if (p.rssi_samples) {
        snprintf(rssi_text, sizeof(rssi_text), "%ld dBm",
                 static_cast<long>(p.rssi_sum / static_cast<int32_t>(p.rssi_samples)));
      } else {
        snprintf(rssi_text, sizeof(rssi_text), "sem amostras válidas");
      }

      if (child) {
        const uint32_t percent = window_minutes ? (p.child_samples * 100U) / window_minutes : 0;
        snprintf(details, sizeof(details),
                 "• %s | 0x%04X | IEEE %016llX | filho %lu min (%lu%% da janela) | LQI %s | RSSI %s | períodos %lu\n",
                 role_name(p.device_type), p.address, static_cast<unsigned long long>(ieee),
                 static_cast<unsigned long>(p.child_samples), static_cast<unsigned long>(percent),
                 lqi_text, rssi_text, static_cast<unsigned long>(p.episodes));
      } else {
        snprintf(details, sizeof(details),
                 "• %s | 0x%04X | IEEE %016llX | pai %lu min | sibling %lu min | outros %lu min | LQI %s | RSSI %s\n",
                 role_name(p.device_type), p.address, static_cast<unsigned long long>(ieee),
                 static_cast<unsigned long>(p.parent_samples), static_cast<unsigned long>(p.sibling_samples),
                 static_cast<unsigned long>(p.other_samples), lqi_text, rssi_text);
      }
      append_line(details);
    };

    append_line("\nFILHOS DIRETOS OBSERVADOS\n");
    if (!child_count) append_line("Nenhum equipamento foi observado como filho nesta janela.\n");
    for (const auto &[ieee, p] : ordered_peers) {
      if (p->child_samples) append_peer(ieee, *p, true);
    }

    append_line("\nROUTERS E OUTROS VIZINHOS\n");
    if (router_count + end_device_count + other_count == 0)
      append_line("Nenhum outro vizinho foi observado nesta janela.\n");
    for (const auto &[ieee, p] : ordered_peers) {
      if (!p->child_samples) append_peer(ieee, *p, false);
    }

    uint32_t active_routes = 0;
    for (const auto &[key, route] : routes_) {
      if (route.active_samples) ++active_routes;
    }
    snprintf(line, sizeof(line), "\nROTAS CONHECIDAS: %u destinos/next-hops | %lu observadas ativas\n",
             static_cast<unsigned>(routes_.size()), static_cast<unsigned long>(active_routes));
    append_line(line);

    std::vector<std::pair<uint32_t, const Route *>> ordered_routes;
    ordered_routes.reserve(routes_.size());
    for (const auto &[key, route] : routes_) ordered_routes.emplace_back(key, &route);
    std::sort(ordered_routes.begin(), ordered_routes.end(), [](const auto &a, const auto &b) {
      if (a.second->active_samples != b.second->active_samples)
        return a.second->active_samples > b.second->active_samples;
      return a.first < b.first;
    });
    const size_t route_limit = std::min<size_t>(ordered_routes.size(), 12);
    for (size_t i = 0; i < route_limit; ++i) {
      const uint16_t destination = static_cast<uint16_t>(ordered_routes[i].first >> 16);
      const uint16_t next_hop = static_cast<uint16_t>(ordered_routes[i].first & 0xFFFF);
      const Route &route = *ordered_routes[i].second;
      const char *status = route.last_status == EZB_NWK_ROUTE_STATE_ACTIVE ? "ativa" :
                           route.last_status == EZB_NWK_ROUTE_STATE_DISCOVERY_UNDERWAY ? "descoberta" :
                           route.last_status == EZB_NWK_ROUTE_STATE_DISCOVERY_FAILED ? "falhou" : "inativa";
      snprintf(line, sizeof(line), "• destino 0x%04X via 0x%04X | ativa %lu/%lu leituras | estado atual %s | expira %u\n",
               destination, next_hop, static_cast<unsigned long>(route.active_samples),
               static_cast<unsigned long>(route.samples), status, route.last_expiry);
      append_line(line);
    }
    if (ordered_routes.size() > route_limit) {
      snprintf(line, sizeof(line), "Mais %u rotas omitidas para manter o relatório compacto.\n",
               static_cast<unsigned>(ordered_routes.size() - route_limit));
      append_line(line);
    }

    if (overflow_) {
      snprintf(line, sizeof(line), "Aviso: limite de %u vizinhos atingido; %lu observações foram omitidas.\n",
               static_cast<unsigned>(MAX_PEERS), static_cast<unsigned long>(overflow_));
      append_line(line);
    }
    if (route_overflow_) {
      snprintf(line, sizeof(line), "Aviso: limite de %u rotas atingido; %lu observações foram omitidas.\n",
               static_cast<unsigned>(MAX_ROUTES), static_cast<unsigned long>(route_overflow_));
      append_line(line);
    }
    if (dropped_reports_) {
      append_line("Relatórios diários anteriores omitidos por fila cheia: " +
                  std::to_string(dropped_reports_) + "\n");
      dropped_reports_ = 0;
    }
  }

  peers_.clear();
  routes_.clear();
  rx_ = tx_ = failed_ = missed_ = sequence_ = overflow_ = route_overflow_ = 0;
  diagnostics_ = {};
  have_traffic_ = false;
  opened_ms_ = millis();
}

int Router::accepted() {
  if (reports_.empty()) return 0;
  auto &report = reports_.front();
  report.pages.pop_front();
  if (!report.pages.empty()) return 0;
  const int date = report.date;
  reports_.pop_front();
  return date;
}

void Router::defer_retry() {
  retry_ms_ = millis();
}
}  // namespace esphome::snifzig_router
