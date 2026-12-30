#include "snifzig_router.h"

#include <cmath>
#include <algorithm>
#include "ezbee/zcl/cluster/custom.h"
#include <ctime>
#include "ezbee/zcl/cluster/temperature_measurement_desc.h"
#include "ezbee/zcl/zcl_general_cmd.h"

#include "esp_attr.h"
#include "nvs.h"
#include "ezbee/aps.h"
#include "esp_sntp.h"
#include "ezbee/zcl/cluster/time.h"
#include "esp_system.h"
#include "esphome/core/application.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"
#include "ezbee/diag.h"
#include "ezbee/nwk.h"
#include "ezbee/zdo.h"
#include "ezbee/zha.h"
#include "ezbee/zcl/cluster/basic_desc.h"
#include "ezbee/zcl/cluster/identify_desc.h"
#include "ezbee/zcl/cluster/on_off_desc.h"
#include "ezbee/zcl/zcl_desc.h"

namespace esphome::snifzig_router {
static constexpr uint32_t MINUTE = 60000;
static constexpr const char *TAG = "snifzig";
static constexpr size_t MAX_PEERS = 96;
static constexpr uint8_t WIFI_ENDPOINT = 2;
static constexpr uint16_t MESH_CLUSTER = 0xFC31;
static Router *router;
static RTC_NOINIT_ATTR uint32_t recovery_marker;
static constexpr uint32_t RECOVERY_MAGIC = 0x534E4946;

static constexpr uint32_t ZIGBEE_FIRST_MAGIC = 0x5A494746;

bool Router::take_recovery_boot() {
  const bool pending = esp_reset_reason() == ESP_RST_SW && recovery_marker == RECOVERY_MAGIC;
  if (pending) recovery_marker = 0;
  return pending;
}

bool Router::zigbee_first_boot() {
  already_rebooted_for_join_ = esp_reset_reason() == ESP_RST_SW && recovery_marker == ZIGBEE_FIRST_MAGIC;
  recovery_marker = 0;
  return already_rebooted_for_join_ || pair_phase_ != PairPhase::NONE;
}

bool Router::store_pair_phase(PairPhase phase) {
  nvs_handle_t handle;
  esp_err_t err = nvs_open("snifzig_router", NVS_READWRITE, &handle);
  if (err == ESP_OK) {
    err = nvs_set_u8(handle, "pair_phase", static_cast<uint8_t>(phase));
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
  }
  if (err != ESP_OK) ESP_LOGE(TAG, "Falha ao guardar pedido de emparelhamento: %s", esp_err_to_name(err));
  return err == ESP_OK;
}

void Router::reboot_for_recovery() {
  recovery_marker = RECOVERY_MAGIC;
  App.safe_reboot();
}

void Router::setup() {
  router = this;
  nvs_handle_t handle;
  if (nvs_open("snifzig_router", NVS_READONLY, &handle) == ESP_OK) {
    uint8_t phase = 0;
    if (nvs_get_u8(handle, "pair_phase", &phase) == ESP_OK && phase <= static_cast<uint8_t>(PairPhase::SEARCH))
      pair_phase_ = static_cast<PairPhase>(phase);
    nvs_close(handle);
  }
  last_sample_ms_ = millis();
  temperature_sensor_config_t config = TEMPERATURE_SENSOR_CONFIG_DEFAULT(-10, 80);
  if (temperature_sensor_install(&config, &temperature_sensor_) != ESP_OK)
    ESP_LOGW(TAG, "Temperatura indisponível");
}

void Router::start() {
  if (state_ != State::OFF || (started_before_ && uint32_t(millis() - last_start_ms_) < 5000)) return;
  started_before_ = true;
  last_start_ms_ = millis();
  join_watch_ms_ = last_start_ms_;
  state_ = State::STARTING;
  retry_mode_ = 0;
  next_temperature_ms_ = millis();
  published_mesh_.fill(0);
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
  ezb_zcl_temperature_measurement_cluster_config_t temp_config{};
  temp_config.measured_value = INT16_MIN;
  temp_config.min_measured_value = -1000;
  temp_config.max_measured_value = 8000;
  auto temp = ezb_zcl_temperature_measurement_create_cluster_desc(&temp_config, EZB_ZCL_CLUSTER_SERVER);
  if (!device || !ep || !cluster || !ident || !clock || !temp) return false;

  ezb_zcl_custom_cluster_config_t mesh_config{};
  mesh_config.cluster_id = MESH_CLUSTER;
  auto mesh = ezb_zcl_custom_create_cluster_desc(&mesh_config, EZB_ZCL_CLUSTER_SERVER);
  MeshSnapshot initial{};
  initial[0] = initial.size() - 1;
  initial[1] = UINT8_MAX;  // Waiting for the first complete neighbor scan.
  if (!mesh || ezb_zcl_custom_cluster_desc_add_attr(mesh, 0, EZB_ZCL_ATTR_TYPE_OCTSTR,
          EZB_ZCL_ATTR_ACCESS_READ | EZB_ZCL_ATTR_ACCESS_REPORTING, initial.data()) != EZB_ERR_NONE)
    return false;

  ezb_zha_mains_power_outlet_config_t wifi_config = EZB_ZHA_MAINS_POWER_OUTLET_CONFIG();
  auto wifi_ep = ezb_zha_create_mains_power_outlet(WIFI_ENDPOINT, &wifi_config);
  if (!wifi_ep) return false;

  ezb_zcl_basic_cluster_desc_add_attr(cluster, EZB_ZCL_ATTR_BASIC_MODEL_IDENTIFIER_ID, model);
  ezb_zcl_basic_cluster_desc_add_attr(cluster, EZB_ZCL_ATTR_BASIC_MANUFACTURER_NAME_ID, maker);
  return ezb_af_endpoint_add_cluster_desc(ep, cluster) == EZB_ERR_NONE &&
         ezb_af_endpoint_add_cluster_desc(ep, mesh) == EZB_ERR_NONE &&
         ezb_af_endpoint_add_cluster_desc(ep, temp) == EZB_ERR_NONE &&
         ezb_af_endpoint_add_cluster_desc(ep, clock) == EZB_ERR_NONE &&
         ezb_af_endpoint_add_cluster_desc(ep, ident) == EZB_ERR_NONE &&
         ezb_af_device_add_endpoint_desc(device, ep) == EZB_ERR_NONE &&
         ezb_af_device_add_endpoint_desc(device, wifi_ep) == EZB_ERR_NONE &&
         ezb_af_device_desc_register(device) == EZB_ERR_NONE &&
         ezb_zcl_time_server_interface_register(1, {device_zcl_time, [](uint32_t) {}}) == EZB_ERR_NONE;
}

// Observe only the coordinator queries seen in the Z2M log. Returning false
// leaves both the ZDO management and ZCL attribute responses to the SDK.
static bool log_coordinator_query(const ezb_apsde_data_ind_t *ind) {
  if (!ind || !ind->asdu || !ezb_address_is_short(&ind->src_address, 0)) return false;
  const uint8_t *frame = ind->asdu;
  if (ind->profile_id == 0 && ind->dst_endpoint == 0 && ind->asdu_length >= 2 &&
      (ind->cluster_id == 0x0031 || ind->cluster_id == 0x0032)) {
    ESP_LOGI(TAG, "RX coordenador: %s seq=%u índice=%u",
             ind->cluster_id == 0x0031 ? "Mgmt_Lqi" : "Mgmt_Rtg", frame[0], frame[1]);
  } else if (ind->profile_id == EZB_AF_HA_PROFILE_ID && ind->dst_endpoint == 1 &&
             ind->cluster_id == EZB_ZCL_CLUSTER_ID_TIME && ind->asdu_length >= 5 &&
             (frame[0] & 0x0F) == 0 && frame[2] == 0) {
    ESP_LOGI(TAG, "RX coordenador: genTime.read seq=%u atributo=0x%04x",
             frame[1], frame[3] | (frame[4] << 8));
  }
  return false;
}

void Router::task(void *arg) {
  auto *self = static_cast<Router *>(arg);
  esp_zigbee_config_t cfg{};
  cfg.platform_config.storage_partition_name = "nvs";
  cfg.platform_config.radio_config.radio_mode = ESP_ZIGBEE_RADIO_MODE_NATIVE;
  cfg.device_config.device_type = EZB_NWK_DEVICE_TYPE_ROUTER;
  cfg.device_config.zczr_config.max_children = MAX_CHILDREN;

  bool clean = true;
  if (esp_zigbee_init(&cfg) == ESP_OK) {
    ezb_apsde_data_indication_handler_register(log_coordinator_query);
    self->association_missing_ = false;
    ezb_bdb_set_router_rejoin_required(self->force_rejoin_.load());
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

// Accessed only from the Zigbee task or while holding the Zigbee stack lock.
bool Router::load_join_channel() {
  if (channel_loaded_) return true;
  nvs_handle_t handle;
  uint8_t channel = 0;
  esp_err_t err = nvs_open("snifzig_router", NVS_READONLY, &handle);
  if (err == ESP_OK) {
    err = nvs_get_u8(handle, "join_channel", &channel);
    nvs_close(handle);
  }
  if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
    ESP_LOGE(TAG, "Falha ao ler canal Zigbee: %s", esp_err_to_name(err));
    return false;
  }
  if (err == ESP_OK && (channel < 11 || channel > 26)) {
    ESP_LOGE(TAG, "Canal Zigbee guardado inválido; usa BOOT longo para emparelhar");
    return false;
  }
  join_channel_ = err == ESP_OK ? channel : 0;
  channel_loaded_ = true;
  return true;
}

bool Router::store_join_channel(uint8_t channel) {
  nvs_handle_t handle;
  esp_err_t err = nvs_open("snifzig_router", NVS_READWRITE, &handle);
  if (err == ESP_OK) {
    err = channel ? nvs_set_u8(handle, "join_channel", channel) : nvs_erase_key(handle, "join_channel");
    if (!channel && err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
  }
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Falha ao guardar/limpar canal Zigbee: %s", esp_err_to_name(err));
    return false;
  }
  join_channel_ = channel;
  channel_loaded_ = true;
  return true;
}

bool Router::begin_commissioning(ezb_bdb_comm_mode_mask_t mode) {
  if (!load_join_channel()) return false;
  const uint32_t mask = join_channel_ ? (1UL << join_channel_) : 0x07FFF800UL;
  if (ezb_aps_set_channel_mask(mask) != EZB_ERR_NONE ||
      ezb_bdb_set_primary_channel_set(mask) != EZB_ERR_NONE ||
      ezb_bdb_set_secondary_channel_set(mask) != EZB_ERR_NONE) {
    ESP_LOGE(TAG, "Falha ao aplicar máscara Zigbee 0x%08lx", static_cast<unsigned long>(mask));
    return false;
  }
  if (join_channel_) ESP_LOGI(TAG, "%s no canal %u", force_rejoin_ ? "Reentrada completa" : "Retoma Zigbee", join_channel_);
  else ESP_LOGI(TAG, "Sem canal de associação guardado: canais Zigbee 11 a 26 disponíveis");
  return ezb_bdb_start_top_level_commissioning(mode) == EZB_ERR_NONE;
}

// Called from the Zigbee task. Local startup success alone does not establish a working mesh path.
void Router::verify_coordinator(bool periodic) {
  periodic_probe_ = periodic;
  ezb_zdo_node_desc_req_t request{};
  request.dst_nwk_addr = 0x0000;
  request.field.nwk_addr_of_interest = 0x0000;
  request.user_ctx = reinterpret_cast<void *>(++probe_generation_);
  request.cb = [](const ezb_zdo_node_desc_req_result_t *result, void *ctx) {
    if (router->state_ != State::RUNNING || reinterpret_cast<uintptr_t>(ctx) != router->probe_generation_)
      return;
    if (result && result->error == EZB_ERR_NONE && result->rsp &&
        result->rsp->status == EZB_ZDP_STATUS_SUCCESS && result->rsp->nwk_addr_of_interest == 0x0000) {
      if (router->periodic_probe_) {
        router->health_reply_ = true;
        ESP_LOGI(TAG, "Verificação periódica: coordenador respondeu");
        return;
      }
      router->force_rejoin_ = false;
      router->joined_ = true;
      ESP_LOGI(TAG, "Ligação Zigbee confirmada pelo coordenador no canal %u", ezb_nwk_get_current_channel());
    } else {
      ESP_LOGW(TAG, "Sem resposta válida do coordenador");
    }
  };
  if (ezb_zdo_node_desc_req(&request) != EZB_ERR_NONE)
    ESP_LOGW(TAG, "Pedido de confirmação ao coordenador recusado");
}

bool Router::signal(const ezb_app_signal_t *event) {
  const auto type = ezb_app_signal_get_type(event);
  if (type == EZB_ZDO_SIGNAL_SKIP_STARTUP) {
    if (router->pair_phase_ == PairPhase::RESET) {
      if (router->store_join_channel(0) && router->store_pair_phase(PairPhase::SEARCH)) {
        ESP_LOGI(TAG, "A repor a associação Zigbee para procurar uma nova rede");
        esp_zigbee_factory_reset();
      }
      return true;
    }
    if (!router->begin_commissioning(EZB_BDB_MODE_INITIALIZATION))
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
      if (router->join_channel_) {
        ESP_LOGW(TAG, "Associação Zigbee ausente; usa BOOT longo para voltar a emparelhar");
        router->association_missing_ = true;
        return true;
      }
      router->steering_ = router->begin_commissioning(EZB_BDB_MODE_NETWORK_STEERING);
      if (!router->steering_) router->retry_mode_ = EZB_BDB_MODE_NETWORK_STEERING;
    } else {
      if (router->pair_phase_ == PairPhase::SEARCH && type != EZB_BDB_SIGNAL_STEERING) {
        // Power may have been lost between committing SEARCH and clearing the old datasets.
        esp_zigbee_factory_reset();
        return true;
      }
      const uint8_t channel = ezb_nwk_get_current_channel();
      if (!router->join_channel_ && channel >= 11 && channel <= 26) {
        // Keep the channel in RAM even if a flash write fails.
        router->join_channel_ = channel;
        router->store_join_channel(channel);
      }
      ESP_LOGI(TAG, "Inicialização Zigbee concluída no canal %u após %lu ms", channel,
               static_cast<unsigned long>(millis() - router->last_start_ms_));
      if (router->pair_phase_ == PairPhase::SEARCH && router->store_pair_phase(PairPhase::NONE))
        router->pair_phase_ = PairPhase::NONE;
      router->retry_mode_ = 0;
      if (type == EZB_BDB_SIGNAL_STEERING) {
        router->joined_ = true;
        router->force_rejoin_ = false;
      } else {
        router->verify_coordinator();
      }
    }
  } else if (type == EZB_ZDO_SIGNAL_LEAVE) {
    router->steering_ = false;
    ++router->probe_generation_;
    router->joined_ = false;
    auto *leave = static_cast<const ezb_zdo_signal_leave_params_t *>(ezb_app_signal_get_params(event));
    if (leave && leave->leave_type == EZB_ZDO_LEAVE_TYPE_RESET) esp_zigbee_factory_reset();
    else router->retry_mode_ = EZB_BDB_MODE_INITIALIZATION;
  }
  return true;
}

bool Router::try_pair() {
  // Called from ESPHome, even when the Zigbee task is unresponsive.
  if (!store_pair_phase(PairPhase::RESET)) return false;
  ESP_LOGI(TAG, "BOOT longo: a reiniciar diretamente em modo de emparelhamento");
  App.safe_reboot();
  return true;
}

bool Router::stop() {
  if (stopped()) return true;
  if (state_ != State::RUNNING) return false;
  if (esp_zigbee_lock_acquire(pdMS_TO_TICKS(50))) {
    read_diagnostics();
    esp_zigbee_lock_release();
  }
  stop_requested_ms_ = millis();
  state_ = State::STOPPING;
  if (esp_zigbee_stop() == ESP_OK) return true;
  state_ = State::RUNNING;
  return false;
}

void Router::read_diagnostics() {
  const uint16_t current = ezb_diag_get_counter(EZB_DIAG_COUNTER_RELAYED_UNICAST);
  if (diagnostic_baseline_valid_) {
    const uint16_t delta = static_cast<uint16_t>(current - last_relayed_);
    relayed_unicast_ += delta;
    relay_total_ += delta;
    if (delta) last_relay_time_ = device_zcl_time();
  }
  last_relayed_ = current;
  diagnostic_baseline_valid_ = true;
}

bool Router::publish_temperature() {
  if (temperature_sensor_enable(temperature_sensor_) != ESP_OK) return false;
  float degrees{};
  const auto status = temperature_sensor_get_celsius(temperature_sensor_, &degrees);
  temperature_sensor_disable(temperature_sensor_);
  if (status != ESP_OK || !std::isfinite(degrees) || degrees < -10 || degrees > 80) return false;
  int16_t value = static_cast<int16_t>(std::lround(degrees * 100));
  if (!esp_zigbee_lock_acquire(pdMS_TO_TICKS(25))) return false;
  const auto cluster = EZB_ZCL_CLUSTER_ID_TEMPERATURE_MEASUREMENT;
  const auto attribute = EZB_ZCL_ATTR_TEMPERATURE_MEASUREMENT_MEASURED_VALUE_ID;
  ezb_zcl_report_attr_cmd_t report{};
  report.cmd_ctrl.fc.direction = EZB_ZCL_CMD_DIRECTION_TO_CLI;
  report.cmd_ctrl.dst_addr.addr_mode = EZB_ADDR_MODE_NONE;  // Bound coordinator endpoint.
  report.cmd_ctrl.src_ep = 1;
  report.cmd_ctrl.cluster_id = cluster;
  report.payload.attr_id = attribute;
  const bool sent = ezb_zcl_set_attr_value(1, cluster, EZB_ZCL_CLUSTER_SERVER, attribute,
                                           EZB_ZCL_STD_MANUF_CODE, &value, false) == 0 &&
                    ezb_zcl_report_attr_cmd_req(&report) == EZB_ERR_NONE;
  esp_zigbee_lock_release();
  return sent;
}

void Router::publish_mesh(ChildAddresses &children, size_t count, uint16_t neighbors) {
  std::sort(children.begin(), children.begin() + count);
  MeshSnapshot value{};
  value[0] = value.size() - 1;
  value[1] = count;
  value[2] = neighbors;
  value[3] = neighbors >> 8;
  for (unsigned i = 0; i < 4; ++i) {
    value[4 + i] = relay_total_ >> (8 * i);
    value[8 + i] = last_relay_time_ >> (8 * i);
  }
  for (size_t i = 0; i < count; ++i) {
    value[12 + 2 * i] = children[i];
    value[13 + 2 * i] = children[i] >> 8;
  }
  if (value == published_mesh_) return;
  if (ezb_zcl_set_attr_value(1, MESH_CLUSTER, EZB_ZCL_CLUSTER_SERVER, 0,
                             EZB_ZCL_STD_MANUF_CODE, value.data(), false) != 0) return;
  ezb_zcl_report_attr_cmd_t report{};
  report.cmd_ctrl.fc.direction = EZB_ZCL_CMD_DIRECTION_TO_CLI;
  report.cmd_ctrl.dst_addr.addr_mode = EZB_ADDR_MODE_NONE;
  report.cmd_ctrl.src_ep = 1;
  report.cmd_ctrl.cluster_id = MESH_CLUSTER;
  report.payload.attr_id = 0;
  if (ezb_zcl_report_attr_cmd_req(&report) == EZB_ERR_NONE) published_mesh_ = value;
}

void Router::sample() {
  if (!joined_ || !esp_zigbee_lock_acquire(pdMS_TO_TICKS(25))) return;
  read_diagnostics();
  ezb_nwk_info_iterator_t it = EZB_NWK_INFO_ITERATOR_INIT;
  ChildAddresses children{};
  size_t child_count = 0;
  uint16_t neighbors = 0;
  ezb_nwk_neighbor_info_t info{};
  ezb_err_t result;
  do {
    result = ezb_nwk_get_next_neighbor(&it, &info);
    if (result != EZB_ERR_NONE) break;

    const uint64_t ieee = info.ieee_addr.u64;
    if (!ieee || ieee == UINT64_MAX) continue;
    if (info.relationship == EZB_NWK_RELATIONSHIP_CHILD) {
      if (child_count < children.size()) children[child_count++] = info.short_addr;
    } else {
      ++neighbors;
    }
    if (!peers_.count(ieee) && peers_.size() >= MAX_PEERS) continue;
    auto &peer = peers_[ieee];
    peer.device_type = info.device_type;
    if (info.relationship == EZB_NWK_RELATIONSHIP_CHILD) peer.was_child = true;
  } while (it != EZB_NWK_INFO_ITERATOR_EOT);
  if (result == EZB_ERR_NONE || result == EZB_ERR_NOT_FOUND) publish_mesh(children, child_count, neighbors);
  esp_zigbee_lock_release();
}

void Router::monitor_connection(uint32_t now) {
  if (state_ != State::RUNNING || !joined_) {
    last_health_probe_ms_ = now;
    health_waiting_ = false;
    health_failures_ = 0;
    return;
  }
  if (health_waiting_) {
    if (health_reply_) {
      health_waiting_ = false;
      health_failures_ = 0;
    } else if (now - last_health_probe_ms_ >= 30000) {
      health_waiting_ = false;
      ++health_failures_;
      ESP_LOGW(TAG, "Verificação periódica: sem confirmação (%u/2)", health_failures_);
    }
  }
  if (health_failures_ >= 2) {
    force_rejoin_ = true;
    joined_ = false;
    join_watch_ms_ = now;
    ESP_LOGW(TAG, "Duas verificações falhadas; a recuperar no canal guardado");
    stop();
    return;
  }
  if (now - last_health_probe_ms_ < 10 * MINUTE) return;
  if (!esp_zigbee_lock_acquire(pdMS_TO_TICKS(50))) {
    // Retry a busy local lock in one second; it says nothing about the network.
    last_health_probe_ms_ = now - 10 * MINUTE + 1000;
    return;
  }
  if (state_ == State::RUNNING && joined_) {
    last_health_probe_ms_ = now;
    health_reply_ = false;
    health_waiting_ = true;
    verify_coordinator(true);
  }
  esp_zigbee_lock_release();
}

void Router::loop() {
  const auto now = millis();
  if (state_ == State::STOPPING && now - stop_requested_ms_ >= 15000) {
    ESP_LOGW(TAG, "Zigbee não confirmou a paragem; a reiniciar o equipamento");
    recovery_marker = ZIGBEE_FIRST_MAGIC;
    App.safe_reboot();
    return;
  }
  if (state_ == State::ERROR) {
    ESP_LOGE(TAG, "Estado do rádio incerto. A reiniciar para recuperar");
    reboot_for_recovery();
    return;
  }

  monitor_connection(now);
  if (joined_) {
    join_watch_ms_ = now;
    join_timeouts_ = 0;
    already_rebooted_for_join_ = false;
  } else if ((state_ == State::RUNNING || state_ == State::STARTING) && !association_missing_ &&
             now - join_watch_ms_ >= 90000) {
    join_watch_ms_ = now;
    force_rejoin_ = true;
    ESP_LOGW(TAG, "Sem ligação confirmada após 90 s; a recuperar com reentrada completa");
    if (state_ == State::STARTING || (!already_rebooted_for_join_ && ++join_timeouts_ >= 3)) {
      recovery_marker = ZIGBEE_FIRST_MAGIC;
      App.safe_reboot();
    } else {
      stop();  // The YAML restarts the stack once OFF and Wi-Fi is disabled.
    }
    return;
  }

  if (pairing_pending_ && try_pair()) pairing_pending_ = false;

  if (state_ == State::RUNNING && retry_mode_ && now - retry_join_ms_ >= 10000 &&
      esp_zigbee_lock_acquire(pdMS_TO_TICKS(20))) {
    retry_join_ms_ = now;
    auto mode = retry_mode_.exchange(0);
    if (mode && !begin_commissioning(static_cast<ezb_bdb_comm_mode_mask_t>(mode))) {
      retry_mode_ = mode;
      ESP_LOGW(TAG, "Pedido Zigbee recusado. Nova tentativa em 10 s");
    } else if (mode == EZB_BDB_MODE_NETWORK_STEERING) {
      steering_ = true;
    }
    esp_zigbee_lock_release();
  }

  if (temperature_sensor_ && state_ == State::RUNNING && joined_ &&
      static_cast<int32_t>(now - next_temperature_ms_) >= 0) {
    next_temperature_ms_ = now + (publish_temperature() ? 5 * MINUTE : 10000);
  }

  if (now - last_sample_ms_ >= MINUTE) {
    last_sample_ms_ = now;
    if (state_ == State::RUNNING) sample();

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

void Router::freeze_report(int date) {
  if (state_ == State::RUNNING && esp_zigbee_lock_acquire(pdMS_TO_TICKS(50))) {
    read_diagnostics();
    esp_zigbee_lock_release();
  }
  if (reports_.size() == 2) {
    ESP_LOGW(TAG, "Fila de dois relatórios cheia. Período diário omitido");
  } else {
    unsigned children = 0, routers = 0, devices = 0, coordinators = 0, others = 0;
    for (const auto &entry : peers_) {
      const auto &peer = entry.second;
      if (peer.was_child) ++children;
      else if (peer.device_type == EZB_NWK_DEVICE_TYPE_ROUTER) ++routers;
      else if (peer.device_type == EZB_NWK_DEVICE_TYPE_END_DEVICE) ++devices;
      else if (peer.device_type == EZB_NWK_DEVICE_TYPE_COORDINATOR) ++coordinators;
      else ++others;
    }
    std::string body = "Pacotes encaminhados: " + std::to_string(relayed_unicast_) +
                       "\nLigações observadas: " + std::to_string(children) + (children == 1 ? " filho" : " filhos");
    auto append = [&](unsigned count, const char *one, const char *many) {
      if (count) body += " · " + std::to_string(count) + " " + (count == 1 ? one : many);
    };
    append(routers, "router vizinho", "routers vizinhos");
    append(devices, "dispositivo final vizinho", "dispositivos finais vizinhos");
    append(coordinators, "coordenador", "coordenadores");
    append(others, "outro vizinho", "outros vizinhos");
    if (reports_.empty()) retry_ms_ = millis();
    reports_.push_back({date, body});
  }
  peers_.clear();
  relayed_unicast_ = 0;
}

int Router::accepted() {
  if (reports_.empty()) return 0;
  const int date = reports_.front().date;
  reports_.pop_front();
  return date;
}

void Router::defer_retry() {
  retry_ms_ = millis();
}
}  // namespace esphome::snifzig_router
