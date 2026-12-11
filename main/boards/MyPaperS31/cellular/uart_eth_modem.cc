// Copyright 2025 Terrence
// SPDX-License-Identifier: Apache-2.0

#include "uart_eth_modem.h"
#include "CellularWakeS31.h"
#include "PhoneCallS31.h"
#include "SmsS31.h"
#include "TcpHandshakeTrace.h"
#include "modem/SmsPdu.h"

#include <cstdio>
#include <cstring>
#include <algorithm>
#include <new>
#include <cstdlib>
#include "time/network_time.h"
#include "wifi/wifi_setting.h"

#include <esp_check.h>
#include <esp_log.h>
#include <esp_mac.h>
#include <esp_timer.h>
#include <esp_rom_sys.h>
#include <hal/gpio_ll.h>
#include <lwip/dns.h>
#include <lwip/tcpip.h>

// Static member definitions
constexpr uint8_t UartEthModem::kHandshakeRequest[];
constexpr uint8_t UartEthModem::kHandshakeAck[];

UartEthModem::UartEthModem(const Config& config) : config_(config) {
    // Generate MAC address
    esp_read_mac(mac_addr_, ESP_MAC_ETH);
    mac_addr_[5] ^= 0x01;  // Make unique

    // Create event group
    event_group_ = xEventGroupCreate();
    if (!event_group_) {
        ESP_LOGE(kTag, "Failed to create event group");
        // Start reports allocation failure; leave the device usable.
    }
}

UartEthModem::~UartEthModem() {
    Stop();

    // Cleanup resources created in constructor
    if (event_group_) {
        vEventGroupDelete(event_group_);
        event_group_ = nullptr;
    }
}

esp_err_t UartEthModem::Start() {
    return StartTransport(true);
}

esp_err_t UartEthModem::Probe(esp_err_t *radio_off_result) {
    if (event_queue_ || initialized_.load()) return ESP_ERR_INVALID_STATE;
    auto result = StartTransport(false);
    if (result == ESP_OK) result = AtDetect();
    if (radio_off_result) {
        std::string response;
        *radio_off_result = result == ESP_OK ? SendAt("AT+CFUN=0", response, 8000) : result;
    }
    const auto cleanup = Stop();
    // No transport resources remain, but keep the dedicated handshake output
    // at idle so a fitted module is not left awake by a floating MRDY pin.
    gpio_set_level(config_.mrdy_pin, 1);
    gpio_set_direction(config_.mrdy_pin, GPIO_MODE_OUTPUT);
    return result != ESP_OK ? result : cleanup;
}

esp_err_t UartEthModem::StartTransport(bool initialize_network) {
    ESP_LOGI(kTag, "%s", initialize_network ? "Starting cellular modem" : "Starting modem hardware probe");
    if (!event_group_) return ESP_ERR_NO_MEM;

    if (initialized_.load()) {
        ESP_LOGW(kTag, "Already started");
        return ESP_ERR_INVALID_STATE;
    }

    stop_flag_ = false;
    handshake_done_ = false;
    registered_ = false;
    initializing_ = true;
    xEventGroupClearBits(event_group_, kEventAllTasksDone | kEventStop | kEventStart);

    // Create event queue FIRST (before GPIO init, since ISR uses it)
    event_queue_ = xQueueCreate(32, sizeof(Event));
    if (!event_queue_) {
        ESP_LOGE(kTag, "Failed to create event queue");
        return ESP_ERR_NO_MEM;
    }

    // Create TX queue for non-blocking transmit from LWIP
    tx_queue_ = xQueueCreate(kTxQueueDepth, sizeof(TxFrame));
    if (!tx_queue_) {
        ESP_LOGE(kTag, "Failed to create TX queue");
        vQueueDelete(event_queue_);
        event_queue_ = nullptr;
        return ESP_ERR_NO_MEM;
    }

    // Initialize UART
    esp_err_t ret = InitUart();
    if (ret != ESP_OK) {
        vQueueDelete(tx_queue_);
        tx_queue_ = nullptr;
        vQueueDelete(event_queue_);
        event_queue_ = nullptr;
        return ret;
    }

    // Initialize GPIO
    ret = InitGpio();
    if (ret != ESP_OK) {
        CleanupResources(false);
        return ret;
    }

    // AT lists may use the full 12-bit payload length. Only CPU copies use
    // this buffer; UHCI continues receiving into its separate DMA buffers.
    reassembly_buffer_ = static_cast<uint8_t*>(heap_caps_malloc_prefer(
        kMaxAtFrameSize, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (!reassembly_buffer_) {
        ESP_LOGE(kTag, "Failed to allocate reassembly buffer");
        CleanupResources(false);
        return ESP_ERR_NO_MEM;
    }
    reassembly_size_ = 0;
    reassembly_expected_ = 0;

    // Initialize UART UHCI DMA controller with buffer pool
    UartUhci::Config uhci_cfg = {
        .uart_port = config_.uart_num,
        .dma_burst_size = 32,
        .rx_pool = {
            .buffer_count = config_.rx_buffer_count,
            .buffer_size = config_.rx_buffer_size,
        },
    };

    ret = uart_uhci_.Init(uhci_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(kTag, "Failed to init UHCI: %s", esp_err_to_name(ret));
        CleanupResources(false);
        return ret;
    }

    // Register UHCI callbacks
    uart_uhci_.SetRxCallback(UhciRxCallbackStatic, this);

    // Note: Don't start DMA receive here, will be started when entering Active state

    // Create main task (handles all events, no blocking operations)
    xTaskCreate([](void* arg) {
        static_cast<UartEthModem*>(arg)->MainTaskRun();
        vTaskDelete(nullptr);
    }, "uart_eth_main", 4096, this, 10, &main_task_);

    // Boot detection needs transport only. Do not run any network, SIM or
    // persistent modem configuration while merely checking physical presence.
    if (initialize_network) {
        xTaskCreate([](void* arg) {
            static_cast<UartEthModem*>(arg)->InitTaskRun();
            vTaskDelete(nullptr);
        }, "uart_eth_init", 4096, this, 4, &init_task_);
    } else {
        xEventGroupSetBits(event_group_, kEventInitTaskDone);
    }

    // Create TX task (dedicated for non-blocking transmit from LWIP)
    xTaskCreate([](void* arg) {
        static_cast<UartEthModem*>(arg)->TxTaskRun();
        vTaskDelete(nullptr);
    }, "uart_eth_tx", 3072, this, 9, &tx_task_);  // Priority slightly lower than main

    if (!main_task_ || (initialize_network && !init_task_) || !tx_task_) {
        ESP_LOGE(kTag, "Failed to create tasks");
        EventBits_t missing = 0;
        if (!main_task_) missing |= kEventMainTaskDone;
        if (!init_task_) missing |= kEventInitTaskDone;
        if (!tx_task_) missing |= kEventTxTaskDone;
        xEventGroupSetBits(event_group_, missing);
        Stop();
        return ESP_ERR_NO_MEM;
    }

    // Signal start (initialization continues asynchronously in InitTaskRun)
    // Failure will be notified via event callback (ErrorInitFailed, ErrorNoSim, etc.)
    // Caller should call Stop() after receiving failure event to cleanup resources
    xEventGroupSetBits(event_group_, kEventStart);

    ESP_LOGI(kTag, "%s", initialize_network ? "UartEthModem starting asynchronously..." : "AT probe transport ready");
    return ESP_OK;
}

esp_err_t UartEthModem::Stop() {
    // Check if there's anything to stop: event_queue_ is created in Start()
    // and destroyed in CleanupResources(). If it exists, tasks may be running.
    if (!event_queue_) {
        return ESP_OK;
    }

    ESP_LOGI(kTag, "Stopping UartEthModem...");

    stop_flag_ = true;
    initializing_ = false;
    if (event_group_) {
        // 取消尚未收到 Start 的初始化任务，部分任务创建失败也能正常汇合。
        xEventGroupSetBits(event_group_, kEventStop | kEventStart);
    }

    // Send Stop event to main task queue to wake it up from xQueueReceive
    // (MainTask may be blocked on portMAX_DELAY in Idle state)
    if (event_queue_) {
        Event event = {.type = EventType::Stop, .rx_buffer = nullptr};
        xQueueSend(event_queue_, &event, 0);
    }

    // Send dummy frame to tx_queue to wake up TxTask from xQueueReceive
    // (TxTask may be blocked on portMAX_DELAY waiting for frame)
    if (tx_queue_) {
        TxFrame dummy_frame = {};
        xQueueSend(tx_queue_, &dummy_frame, 0);
    }

    // Wait for tasks to finish
    if (event_group_) {
        for (;;) {
            const auto bits = xEventGroupWaitBits(event_group_, kEventAllTasksDone, pdFALSE, pdTRUE, pdMS_TO_TICKS(10000));
            if ((bits & kEventAllTasksDone) == kEventAllTasksDone) break;
            // 未退出的任务仍引用队列和 DMA，不能按部分完成位提前释放。
            ESP_LOGE(kTag, "Waiting for modem tasks to stop: missing=0x%lx",
                     static_cast<unsigned long>(kEventAllTasksDone & ~bits));
        }
    }
    main_task_ = nullptr;
    init_task_ = nullptr;
    tx_task_ = nullptr;

    // AT requests observe kEventStop before their queues/UHCI are released.
    std::lock_guard<std::mutex> at_lock(at_mutex_);
    // Cleanup all resources including the data netif
    CleanupResources(true);

    initialized_ = false;

    ESP_LOGI(kTag, "UartEthModem stopped");
    return ESP_OK;
}

esp_err_t UartEthModem::SendAt(const std::string& cmd, std::string& response, uint32_t timeout_ms) {
    return SendAtCollectUntil(cmd, response, timeout_ms, "OK");
}

esp_err_t UartEthModem::SendAtCollectUntil(const std::string& cmd, std::string& response,
                                          uint32_t timeout_ms, const char* done_marker) {
    if (!done_marker || !done_marker[0]) return ESP_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> lock(at_mutex_);
    const auto payload = cmd.empty() || cmd.back() != '\r' ? cmd + '\r' : cmd;
    const auto ret = SendAtPayloadLocked(payload, response, timeout_ms, done_marker);
    if (ret == ESP_ERR_TIMEOUT)
        ESP_LOGW(kTag, "AT collect timeout: %s bytes=%zu", cmd.c_str(), response.size());
    return ret;
}

esp_err_t UartEthModem::SendSms(const char* address, const char* text, bool& pdu_ready) {
    if (!address || !text || !*text) return ESP_ERR_INVALID_ARG;
    std::string number;
    if (*address == '+') number = '+';
    for (const char* ch = address; *ch; ++ch) {
        if (*ch >= '0' && *ch <= '9') number += *ch;
        else if (*ch != '+' && *ch != ' ' && *ch != '-') return ESP_ERR_INVALID_ARG;
    }
    const auto digits = number.size() - size_t(number.starts_with('+'));
    if (digits == 0 || digits > 20) return ESP_ERR_INVALID_ARG;

    const std::string_view message(text);
    const bool plain = std::all_of(message.begin(), message.end(), [](unsigned char byte) {
        // Keep framing characters and non-ASCII bytes out of the AT string.
        return byte >= 0x20 && byte <= 0x7e && byte != '"' && byte != '\\' && byte != ',' && byte != char(0x60);
    });
    size_t units = message.size();
    const auto body = plain ? std::string(message) : sms_pdu::utf8_to_ucs2_hex(text, &units);
    if (units == 0 || units > 70) return ESP_ERR_INVALID_ARG;

    std::lock_guard<std::mutex> lock(at_mutex_);
    std::string response;
    if (sms_send_support_ == SmsSendSupport::Unknown) {
        const auto queried = SendAtPayloadLocked("AT+ECSMSSEND=?\r", response, 1500, "OK");
        const auto reply = mypaper::board::s31::sms::parse_send_reply(response);
        if (queried == ESP_OK && reply.ok) {
            sms_send_support_ = SmsSendSupport::Supported;
        } else if (queried == ESP_FAIL && reply.error) {
            sms_send_support_ = SmsSendSupport::Unsupported;
        } else {
            return queried == ESP_OK ? ESP_ERR_INVALID_RESPONSE : queried;
        }
    }
    // Choose the legacy path only before any submission has been attempted.
    if (sms_send_support_ == SmsSendSupport::Unsupported) {
        std::string pdu;
        size_t tpdu_bytes = 0;
        if (!sms_pdu::make_ucs2_submit_pdu(number.c_str(), text, &pdu, &tpdu_bytes, nullptr))
            return ESP_ERR_INVALID_ARG;
        return SendSmsPduLocked(pdu, tpdu_bytes);
    }

    auto set_format = [&](int format) {
        auto result = SendAtPayloadLocked("AT+CMGF=" + std::to_string(format) + '\r',
                                          response, 1500, "OK");
        if (result != ESP_OK) return result;
        result = SendAtPayloadLocked("AT+CMGF?\r", response, 1500, "OK");
        if (result != ESP_OK) return result;
        const auto label = response.find("+CMGF:");
        int current = -1;
        if (label == std::string::npos ||
            std::sscanf(response.c_str() + label, "+CMGF: %d", &current) != 1 || current != format)
            return ESP_ERR_INVALID_RESPONSE;
        return ESP_OK;
    };
    auto restore_text_parameters = [&]() {
        if (sms_text_parameters_to_restore_.empty()) return ESP_OK;
        const auto result = SendAtPayloadLocked(sms_text_parameters_to_restore_, response, 1500, "OK");
        if (result == ESP_OK) sms_text_parameters_to_restore_.clear();
        return result;
    };

    struct TextParameters {
        unsigned fo = 0, vp = 0, pid = 0, dcs = 0;
    };
    auto read_text_parameters = [&](TextParameters& params) {
        const auto result = SendAtPayloadLocked("AT+CSMP?\r", response, 1500, "OK");
        if (result != ESP_OK) return result;
        const auto label = response.find("+CSMP:");
        if (label == std::string::npos ||
            std::sscanf(response.c_str() + label, "+CSMP: %u , %u , %u , %u",
                        &params.fo, &params.vp, &params.pid, &params.dcs) != 4 ||
            params.fo > 255 || params.vp > 255 || params.pid > 255 || params.dcs > 255)
            return ESP_ERR_INVALID_RESPONSE;
        return ESP_OK;
    };

    auto result = set_format(1);
    if (result == ESP_OK) result = restore_text_parameters();
    if (result == ESP_OK) {
        TextParameters previous;
        result = read_text_parameters(previous);
        const unsigned out_dcs = plain ? 0 : 8;
        if (result == ESP_OK && (previous.dcs != out_dcs || (previous.fo & 0x40))) {
            sms_text_parameters_to_restore_ =
                "AT+CSMP=" + std::to_string(previous.fo) + ',' + std::to_string(previous.vp) +
                ',' + std::to_string(previous.pid) + ',' + std::to_string(previous.dcs) + '\r';
            // Select the alphabet for a standalone SMS, then verify the change.
            result = SendAtPayloadLocked("AT+CSMP=17,167,0," + std::to_string(out_dcs) + '\r',
                                         response, 1500, "OK");
            if (result == ESP_OK) {
                TextParameters current;
                result = read_text_parameters(current);
                if (result == ESP_OK && (current.dcs != out_dcs || (current.fo & 0x40)))
                    result = ESP_ERR_INVALID_RESPONSE;
            }
        } else if (plain && response.find("+CSMP:") == std::string::npos) {
            const auto reply = mypaper::board::s31::sms::parse_send_reply(response);
            if ((result == ESP_FAIL && reply.error) ||
                (result == ESP_ERR_INVALID_RESPONSE && reply.ok)) {
                // Retain the modem's text defaults if it has no CSMP read command.
                result = ESP_OK;
            }
        }
    }
    if (result == ESP_OK) {
        const auto address_type = number.starts_with('+') ? 145 : 129;
        const auto payload = "AT+ECSMSSEND=1,\"" + number + "\"," + std::to_string(address_type) +
                             ",\"" + body + "\"\r";
        result = SendAtPayloadLocked(payload, response, 60000, "+CMGS:", AtReply::SmsSubmit);
    }

    const auto parameters_restored = restore_text_parameters();
    const auto pdu_restored = set_format(0);
    pdu_ready = pdu_restored == ESP_OK;
    ESP_LOG_LEVEL(pdu_ready && parameters_restored == ESP_OK && result == ESP_OK ? ESP_LOG_INFO : ESP_LOG_WARN,
                  "S31_SMS", "ECSMSSEND encoding=%s result=%s restore_pdu=%s restore_csmp=%s",
                  plain ? "text" : "ucs2", esp_err_to_name(result),
                  esp_err_to_name(pdu_restored), esp_err_to_name(parameters_restored));
    return result;
}

esp_err_t UartEthModem::SendSmsPduLocked(const std::string& pdu, size_t tpdu_bytes) {
    if (sms_editors_unavailable_) return ESP_ERR_NOT_SUPPORTED;
    std::string response;
    const std::string cancel(1, '\x1b');
    const auto body = pdu + '\x1a';
    sms_prompt_active_.store(true);
    const auto prompt = SendAtPayloadLocked("AT+CMGS=" + std::to_string(tpdu_bytes) + '\r',
                                            response, 5000, ">", AtReply::SmsPrompt);
    if (prompt == ESP_OK) {
        const auto result = SendAtPayloadLocked(body, response, 60000, "+CMGS:", AtReply::SmsSubmit);
        if (result != ESP_OK && result != ESP_FAIL && !stop_flag_.load())
            SendAtPayloadLocked(cancel, response, 700, "OK");
        return result;
    }
    if (prompt == ESP_ERR_TIMEOUT || prompt == ESP_ERR_NOT_SUPPORTED)
        SendAtPayloadLocked(cancel, response, 700, "OK");
    sms_prompt_active_.store(false);
    // When CMGS has no editor prompt, nothing has been submitted. Try the
    // standard storage path before sending any PDU over the wire.
    if (prompt == ESP_ERR_NOT_SUPPORTED) return SendStoredSmsLocked(body, tpdu_bytes);
    return prompt;
}

esp_err_t UartEthModem::SendStoredSmsLocked(const std::string& body, size_t tpdu_bytes) {
    std::string response;
    const auto storage_result = SendAtPayloadLocked("AT+CPMS?\r", response, 2000, "OK");
    if (storage_result != ESP_OK) {
        ESP_LOGW("S31_SMS", "draft storage query failed: %s", esp_err_to_name(storage_result));
        return storage_result;
    }
    char read_store[16]{}, write_store[16]{};
    unsigned used = 0, capacity = 0;
    const auto storage = response.find("+CPMS:");
    if (storage == std::string::npos ||
        std::sscanf(response.c_str() + storage, "+CPMS: \"%15[^\"]\" , %*u , %*u , \"%15[^\"]\" , %u , %u",
                    read_store, write_store, &used, &capacity) != 4 ||
        std::string_view(read_store) != write_store) {
        // CMGD uses the read store, while CMGW and CMSS use the write
        // store. Never clean up an index from a different storage.
        ESP_LOGW("S31_SMS", "draft storage cannot be matched: read=%s write=%s", read_store, write_store);
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (used >= capacity) {
        ESP_LOGW("S31_SMS", "draft storage is full: used=%u capacity=%u", used, capacity);
        return ESP_ERR_NO_MEM;
    }

    const std::string cancel(1, '\x1b');
    sms_prompt_active_.store(true);
    const auto prompt = SendAtPayloadLocked("AT+CMGW=" + std::to_string(tpdu_bytes) + ",2\r",
                                            response, 5000, ">", AtReply::SmsPrompt);
    if (prompt != ESP_OK) {
        // Both editor commands returned a bare OK in the same AT session.
        if (prompt == ESP_ERR_NOT_SUPPORTED) sms_editors_unavailable_ = true;
        if (prompt == ESP_ERR_TIMEOUT || prompt == ESP_ERR_NOT_SUPPORTED)
            SendAtPayloadLocked(cancel, response, 700, "OK");
        sms_prompt_active_.store(false);
        return prompt;
    }

    const auto stored = SendAtPayloadLocked(body, response, 8000, "+CMGW:", AtReply::SmsSubmit);
    if (stored != ESP_OK) {
        if (stored != ESP_FAIL && !stop_flag_.load())
            SendAtPayloadLocked(cancel, response, 700, "OK");
        return stored;
    }
    const int index = mypaper::board::s31::sms::parse_send_reply(response, "+CMGW:").reference;
    if (index < 0) return ESP_ERR_INVALID_RESPONSE;
    const auto id = std::to_string(index);
    const auto checked = SendAtPayloadLocked("AT+CMGR=" + id + '\r', response, 2000, "OK");
    if (checked != ESP_OK || !mypaper::board::s31::sms::matches_stored_draft(
            response, std::string_view(body).substr(0, body.size() - 1))) {
        ESP_LOGW("S31_SMS", "draft readback did not verify: %s", esp_err_to_name(checked));
        return checked != ESP_OK ? checked : ESP_ERR_INVALID_RESPONSE;
    }
    const auto sent = SendAtPayloadLocked("AT+CMSS=" + id + '\r', response, 60000, "+CMSS:", AtReply::SmsSubmit);
    if (sent == ESP_OK || sent == ESP_FAIL) {
        const auto removed = SendAtPayloadLocked("AT+CMGD=" + id + '\r', response, 2000, "OK");
        if (removed != ESP_OK)
            ESP_LOGW("S31_SMS", "draft cleanup failed: %s", esp_err_to_name(removed));
    }
    return sent;
}

esp_err_t UartEthModem::SendAtPayloadLocked(const std::string& payload, std::string& response,
                                           uint32_t timeout_ms, const char* marker, AtReply reply) {
    response.clear();
    if (stop_flag_.load() || (!handshake_done_.load() && !initializing_.load() && !initialized_.load())) {
        if (reply == AtReply::SmsSubmit) sms_prompt_active_.store(false);
        return ESP_ERR_INVALID_STATE;
    }
    constexpr EventBits_t at_events = kEventAtResponse | kEventSmsProgress;
    {
        std::lock_guard<std::mutex> lock(at_response_mutex_);
        at_command_response_.clear();
        at_until_marker_ = marker;
        at_reply_ = reply;
        waiting_for_at_response_ = true;
        xEventGroupClearBits(event_group_, at_events);
    }
    const auto started = esp_timer_get_time();
    const auto wire = SendFrame(reinterpret_cast<const uint8_t*>(payload.data()), payload.size(),
                                FrameType::kAtCommand);
    if (reply == AtReply::SmsSubmit) sms_prompt_active_.store(false);
    const auto written = esp_timer_get_time();
    EventBits_t bits = 0;
    if (wire == ESP_OK || (wire == ESP_ERR_TIMEOUT && reply != AtReply::Command)) {
        const auto events = (reply == AtReply::Command ? kEventAtResponse : at_events) | kEventStop;
        bits = xEventGroupWaitBits(event_group_, events, pdTRUE, pdFALSE, pdMS_TO_TICKS(timeout_ms));
        if ((bits & kEventSmsProgress) && !(bits & (kEventAtResponse | kEventStop))) {
            // Allow a separate editor prompt or the final OK after CMGS.
            bits |= xEventGroupWaitBits(event_group_, kEventAtResponse | kEventStop,
                                        pdTRUE, pdFALSE, pdMS_TO_TICKS(1000));
        }
    }
    {
        std::lock_guard<std::mutex> lock(at_response_mutex_);
        response.swap(at_command_response_);
        waiting_for_at_response_ = false;
        at_until_marker_.clear();
    }

    if (reply != AtReply::Command) {
        const auto parsed = mypaper::board::s31::sms::parse_send_reply(
            response, reply == AtReply::SmsSubmit ? marker : "+CMGS:");
        const bool editor_ack = reply == AtReply::SmsPrompt && wire == ESP_OK &&
                                parsed.ok && !parsed.prompt && !parsed.error;
        const bool draft = std::string_view(marker) == "+CMGW:";
        auto result = wire;
        if (bits & kEventStop) result = ESP_ERR_INVALID_STATE;
        else if (parsed.error) result = ESP_FAIL;
        else if (reply == AtReply::SmsSubmit && parsed.reference >= 0) result = ESP_OK;
        else if (reply == AtReply::SmsPrompt && parsed.prompt) result = ESP_OK;
        else if (editor_ack) result = ESP_ERR_NOT_SUPPORTED;
        else if (wire == ESP_OK || wire == ESP_ERR_TIMEOUT) {
            result = reply == AtReply::SmsSubmit && !draft ? ESP_ERR_NOT_FINISHED : ESP_ERR_TIMEOUT;
        }
        const char* stage = "submit";
        if (reply == AtReply::SmsPrompt) stage = payload.starts_with("AT+CMGW=") ? "draft-prompt" : "prompt";
        else if (payload.starts_with("AT+ECSMSSEND=")) stage = "ecsmssend";
        else if (draft) stage = "draft-store";
        else if (std::string_view(marker) == "+CMSS:") stage = "submit-stored";
        ESP_LOG_LEVEL(result == ESP_OK ? ESP_LOG_INFO : ESP_LOG_WARN, "S31_SMS",
                      "send stage=%s tx=%s tx_time=%lld ms wait=%lld ms bytes=%u "
                      "prompt=%d ref=%d ok=%d editor_ack=%d cms=%d result=%s",
                      stage, esp_err_to_name(wire),
                      static_cast<long long>((written - started) / 1000),
                      static_cast<long long>((esp_timer_get_time() - written) / 1000),
                      unsigned(response.size()), parsed.prompt, parsed.reference, parsed.ok,
                      editor_ack, parsed.cms_error, esp_err_to_name(result));
        return result;
    }

    if (payload.starts_with("AT+CMGL=") &&
        (wire != ESP_OK || !(bits & kEventAtResponse))) {
        ESP_LOGW(kTag, "CMGL transport: tx=%s tx_ms=%ld wait_ms=%ld bytes=%zu",
                 esp_err_to_name(wire), long((written - started) / 1000),
                 long((esp_timer_get_time() - written) / 1000), response.size());
    }
    if (wire != ESP_OK) return wire;
    if (bits & kEventStop) return ESP_ERR_INVALID_STATE;
    if (!(bits & kEventAtResponse)) return ESP_ERR_TIMEOUT;
    if (response.find("+CME ERROR") != std::string::npos ||
        response.find("+CMS ERROR") != std::string::npos ||
        (response.find("ERROR") != std::string::npos && response.find(marker) == std::string::npos))
        return ESP_FAIL;
    return ESP_OK;
}

bool UartEthModem::IsReadyForLightSleep() {
    return working_state_.load() == WorkingState::Idle && !uart_uhci_.IsReceiving() &&
           !IsSrdyLow() && gpio_get_level(config_.mrdy_pin) != 0 &&
           uxQueueMessagesWaiting(tx_queue_) == 0;
}

void UartEthModem::SetNetworkEventCallback(UartEthModemEventCallback callback) {
    network_event_callback_ = std::move(callback);
}

std::string UartEthModem::GetImei() {
    if (imei_.empty()) {
        std::string resp;
        if (SendAt("AT+CGSN=1", resp) == ESP_OK) {
            // Parse +CGSN: "IMEI" using sscanf, consistent with C implementation
            char imei[16] = {0};
            if (sscanf(resp.c_str(), "\r\n+CGSN: \"%15s", imei) == 1) {
                imei_ = imei;
            }
        }
    }
    return imei_;
}

std::string UartEthModem::GetImsi() {
    if (imsi_.empty()) {
        std::string resp;
        if (SendAt("AT+CIMI", resp) == ESP_OK) {
            // Parse response using sscanf, consistent with C implementation
            char imsi[16] = {0};
            if (sscanf(resp.c_str(), "\r\n%15s", imsi) == 1) {
                imsi_ = imsi;
            }
        }
    }
    return imsi_;
}

std::string UartEthModem::GetIccid() {
    if (iccid_.empty()) {
        std::string resp;
        if (SendAt("AT+ECICCID", resp) == ESP_OK) {
            // Parse +ECICCID: ICCID using sscanf, consistent with C implementation
            char iccid[21] = {0};
            if (sscanf(resp.c_str(), "\r\n+ECICCID: %20s", iccid) == 1) {
                iccid_ = iccid;
            }
        }
    }
    return iccid_;
}

std::string UartEthModem::GetCarrierName() {
    std::string resp;
    if (SendAt("AT+COPS?", resp) == ESP_OK) {
        // Parse +COPS: mode,format,"operator",act using sscanf
        int mode = 0, format = 0, act = 0;
        char operator_name[64] = {0};
        if (sscanf(resp.c_str(), "\r\n+COPS: %d,%d,\"%63[^\"]\",%d", &mode, &format, operator_name, &act) >= 3) {
            carrier_name_ = operator_name;
        }
    }
    return carrier_name_;
}

std::string UartEthModem::GetModuleRevision() {
    if (module_revision_.empty()) {
        std::string resp;
        if (SendAt("AT+CGMR", resp) == ESP_OK) {
            // Parse response using sscanf, consistent with C implementation
            char revision[128] = {0};
            if (resp.find("+CGMR:") != std::string::npos) {
                // Format: "\r\n+CGMR: \r\n<version>\r\n"
                if (sscanf(resp.c_str(), "\r\n+CGMR: \r\n%127[^\r\n]", revision) == 1) {
                    module_revision_ = revision;
                }
            } else {
                // Format: "\r\n<version>\r\n"
                if (sscanf(resp.c_str(), "\r\n%127[^\r\n]", revision) == 1) {
                    module_revision_ = revision;
                }
            }
        }
    }
    return module_revision_;
}

int UartEthModem::GetSignalStrength() {
    if (!initialized_.load()) {
        return 99;
    }
    if (cell_info_.stat == 2) {
        return 99;
    }

    std::string resp;
    if (SendAt("AT+CSQ", resp, 500) == ESP_OK) {
        // Parse +CSQ: rssi,ber
        auto pos = resp.find("+CSQ:");
        if (pos != std::string::npos) {
            int rssi = 99;
            sscanf(resp.c_str() + pos, "+CSQ: %d", &rssi);
            signal_strength_ = rssi;
        }
    }
    return signal_strength_;
}

UartEthModem::CellInfo UartEthModem::GetCellInfo() {
    std::string resp;
    if (SendAt("AT+CEREG?", resp) == ESP_OK) {
        ParseAtResponse(resp);
    }
    return cell_info_;
}

const char* UartEthModem::GetNetworkEventName(UartEthModemEvent event) {
    switch (event) {
        case UartEthModemEvent::Connecting: return "Connecting";
        case UartEthModemEvent::Connected: return "Connected";
        case UartEthModemEvent::Disconnected: return "Disconnected";
        case UartEthModemEvent::ErrorNoSim: return "ErrorNoSim";
        case UartEthModemEvent::ErrorRegistrationDenied: return "ErrorRegistrationDenied";
        case UartEthModemEvent::ErrorInitFailed: return "ErrorInitFailed";
        case UartEthModemEvent::ErrorNoModem: return "ErrorNoModem";
        default: return "Unknown";
    }
}

// Private methods

esp_err_t UartEthModem::InitUart() {
    // UHCI DMA mode: only configure UART params, don't install driver (UHCI takes over)
    // Zero-initialize and assign per-field so newly added uart_config_t members
    // across ESP-IDF versions (e.g. rx_glitch_filt_thresh in 6.2) stay defaulted
    // without tripping -Werror=missing-field-initializers.
    uart_config_t uart_config = {};
    uart_config.baud_rate = config_.baud_rate;
    uart_config.data_bits = UART_DATA_8_BITS;
    uart_config.parity = UART_PARITY_DISABLE;
    uart_config.stop_bits = UART_STOP_BITS_1;
    uart_config.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
    uart_config.rx_flow_ctrl_thresh = 0;
    uart_config.source_clk = UART_SCLK_DEFAULT;
    esp_err_t ret = uart_param_config(config_.uart_num, &uart_config);
    ESP_RETURN_ON_ERROR(ret, kTag, "Failed to configure UART");

    ret = uart_set_pin(config_.uart_num, config_.tx_pin, config_.rx_pin, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    ESP_RETURN_ON_ERROR(ret, kTag, "Failed to set UART pins");

    gpio_set_pull_mode(config_.rx_pin, GPIO_PULLUP_ONLY);

    return ESP_OK;
}

esp_err_t UartEthModem::InitGpio() {
    // MRDY is driven by the host. Enable the input buffer so the sleep
    // readiness check can read the actual level even while driving the pin.
    gpio_config_t io_conf = {};
    io_conf.pin_bit_mask = (1ULL << config_.mrdy_pin);
    io_conf.mode = GPIO_MODE_INPUT_OUTPUT;
    io_conf.pull_up_en = GPIO_PULLUP_DISABLE;
    io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io_conf.intr_type = GPIO_INTR_DISABLE;
    esp_err_t ret = gpio_config(&io_conf);
    ESP_RETURN_ON_ERROR(ret, kTag, "Failed to configure MRDY pin");

    // Set MRDY high initially (idle)
    gpio_set_level(config_.mrdy_pin, 1);
    gpio_sleep_sel_dis(config_.mrdy_pin);

    // SRDY pin (input with interrupt) - Slave Ready/Busy
    io_conf.pin_bit_mask = (1ULL << config_.srdy_pin);
    io_conf.mode = GPIO_MODE_INPUT;
    // High is idle. Bias the input when the optional modem is absent rather
    // than allowing noise to continuously trigger the low-level ISR.
    io_conf.pull_up_en = GPIO_PULLUP_ENABLE;
    io_conf.intr_type = GPIO_INTR_DISABLE;
    ret = gpio_config(&io_conf);
    ESP_RETURN_ON_ERROR(ret, kTag, "Failed to configure SRDY pin");

    // Enable GPIO wakeup on low level (for light sleep)
    ret = gpio_wakeup_enable(config_.srdy_pin, GPIO_INTR_LOW_LEVEL);
    ESP_RETURN_ON_ERROR(ret, kTag, "Failed to enable GPIO wakeup");

    srdy_pin_isr_ = config_.srdy_pin;

    // Install ISR handler
    ret = gpio_isr_handler_add(config_.srdy_pin, SrdyIsrHandler, this);
    ESP_RETURN_ON_ERROR(ret, kTag, "Failed to add ISR handler");

    // Initially configure for wakeup (low level trigger)
    ConfigureSrdyInterrupt(kSrdyInterruptForWakeup);

    return ESP_OK;
}

esp_err_t UartEthModem::InitDataNetif() {
    esp_netif_config_t config = ESP_NETIF_DEFAULT_ETH();
    esp_netif_inherent_config_t base = *config.base;
    base.flags = static_cast<esp_netif_flags_t>(base.flags & ~ESP_NETIF_FLAG_GARP);
    base.if_key = "S31_NT26";
    base.if_desc = "nt26";
    config.base = &base;
    eth_netif_ = esp_netif_new(&config);
    if (!eth_netif_) return ESP_ERR_NO_MEM;

    esp_netif_driver_ifconfig_t driver{};
    driver.handle = this;
    driver.transmit = [](void *context, void *buffer, size_t size) -> esp_err_t {
        auto *self = static_cast<UartEthModem *>(context);
        if (!self->data_enabled_.load()) return ESP_ERR_INVALID_STATE;
        return self->EnqueueTxFrame(static_cast<const uint8_t *>(buffer), size);
    };
    driver.driver_free_rx_buffer = [](void *, void *buffer) { free(buffer); };
    auto result = esp_netif_set_driver_config(eth_netif_, &driver);
    if (result == ESP_OK) result = esp_netif_set_mac(eth_netif_, mac_addr_);
    if (result == ESP_OK) {
        result = esp_event_handler_instance_register(IP_EVENT, IP_EVENT_ETH_GOT_IP,
                                                      &IpEventHandler, this, &ip_event_handler_instance_);
    }
    if (result != ESP_OK) DeinitDataNetif();
    return result;
}

void UartEthModem::DeinitUart() {
    // UHCI mode: UART driver is not installed, just disconnect pins and reset GPIO
    // Disconnect UART pins (set to UART_PIN_NO_CHANGE disconnects the signal)
    uart_set_pin(config_.uart_num, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE,
                 UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    // Reset GPIO pins to default state (input, no pull) to save power
    gpio_reset_pin(config_.tx_pin);
    gpio_reset_pin(config_.rx_pin);
}

void UartEthModem::DeinitGpio() {
    gpio_intr_disable(config_.srdy_pin);
    gpio_wakeup_disable(config_.srdy_pin);
    gpio_isr_handler_remove(config_.srdy_pin);
    srdy_pin_isr_ = GPIO_NUM_NC;
    // Re-enable sleep select (was disabled in InitGpio for MRDY)
    gpio_sleep_sel_en(config_.mrdy_pin);
    // Reset GPIO pins to default state (input, no pull) to save power
    gpio_reset_pin(config_.mrdy_pin);
    gpio_reset_pin(config_.srdy_pin);
}

void UartEthModem::DeinitDataNetif() {
    (void)SetDataEnabled(false);
    if (ip_event_handler_instance_) {
        esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_ETH_GOT_IP, ip_event_handler_instance_);
        ip_event_handler_instance_ = nullptr;
    }
    if (eth_netif_) {
        esp_netif_destroy(eth_netif_);
        eth_netif_ = nullptr;
    }
}

void UartEthModem::ReleaseTxCompletion(TxCompletion* completion) {
    if (completion && completion->refs.fetch_sub(1) == 1) {
        vSemaphoreDelete(completion->done);
        delete completion;
    }
}

void UartEthModem::CompleteTxFrame(TxCompletion* completion, esp_err_t result) {
    if (!completion) return;
    completion->result = result;
    xSemaphoreGive(completion->done);
    ReleaseTxCompletion(completion);
}

// TX task: unified task for all frame transmission
// All frames (AT commands, handshake, Ethernet) go through this single path,
// eliminating resource contention between SendFrame and direct UHCI access.
void UartEthModem::TxTaskRun() {
    ESP_LOGD(kTag, "TX task started");

    while (!stop_flag_.load()) {
        TxFrame frame;
        // Wait for frame in queue (blocks here, not in LWIP context)
        if (xQueueReceive(tx_queue_, &frame, portMAX_DELAY) == pdTRUE) {
            if (stop_flag_.load()) {
                // Cleanup frame if stopping
                if (frame.data) {
                    free(frame.data);
                }
                // Notify waiter if any
                CompleteTxFrame(frame.completion, ESP_ERR_INVALID_STATE);
                break;
            }

            esp_err_t ret = ESP_OK;
            bool sent = false, acked = false;
            uint32_t tcp_ticket = 0;
            if (frame.length >= sizeof(FrameHeader)) {
                const auto *header = reinterpret_cast<const FrameHeader *>(frame.data);
                if (header->GetType() == FrameType::kEthernet) {
                    if (!frame.completion && !data_enabled_.load()) {
                        free(frame.data);
                        continue;
                    }
                    const size_t size = header->GetPayloadLength();
                    if (size <= frame.length - sizeof(FrameHeader)) {
                        tcp_ticket = nt26::TcpHandshakeTrace::tx_begin(frame.data + sizeof(FrameHeader), size);
                    }
                }
            }

            // Enter active state if needed (via MainTask)
            if (working_state_.load() != WorkingState::Active) {
                Event event = {.type = EventType::TxRequest, .rx_buffer = nullptr};
                xQueueSend(event_queue_, &event, pdMS_TO_TICKS(10));

                // Wait for active state
                EventBits_t bits = xEventGroupWaitBits(
                    event_group_,
                    kEventActiveState | kEventStop,
                    pdFALSE,
                    pdFALSE,
                    pdMS_TO_TICKS(200) // Increased from 50ms for slow wakeup
                );

                if (bits & kEventStop) {
                    ret = ESP_ERR_INVALID_STATE;
                    goto done;
                }

                if (!(bits & kEventActiveState)) {
                    ESP_LOGE(kTag, "TX task: timeout waiting for active state");
                    ret = ESP_ERR_TIMEOUT;
                    goto done;
                }
            }

            // Update activity time
            last_activity_time_us_ = esp_timer_get_time();

            // Clear event bits before sending
            gpio_set_intr_type(config_.srdy_pin, GPIO_INTR_NEGEDGE);
            gpio_intr_enable(config_.srdy_pin);
            xEventGroupClearBits(event_group_, kEventSrdyHigh);

            // Transmit via UHCI (Synchronous FIFO mode)
            ret = uart_uhci_.Transmit(frame.data, frame.length);
            sent = ret == ESP_OK;
            if (!sent) {
                ESP_LOGE(kTag, "TX task: UHCI transmit failed: %s", esp_err_to_name(ret));
                goto done;
            }

            // Wait for ACK (SRDY high)
            {
                EventBits_t bits = xEventGroupWaitBits(
                    event_group_,
                    kEventSrdyHigh | kEventStop,
                    pdTRUE,   // clear on exit
                    pdFALSE,  // wait for any bit
                    pdMS_TO_TICKS(kAckTimeoutMs)
                );

                if (bits & kEventStop) {
                    ret = ESP_ERR_INVALID_STATE;
                    goto done;
                }

                acked = (bits & kEventSrdyHigh) != 0;
                if (!acked) {
                    // ACK timeout - assume data was received
                    ESP_LOGW(kTag, "TX task: ACK timeout in %ld us", (long)(esp_timer_get_time() - last_activity_time_us_));
                }
            }

done:
            nt26::TcpHandshakeTrace::tx_done(tcp_ticket, sent, acked);
            ConfigureSrdyInterrupt(kSrdyInterruptForAck);
            // Cleanup and notify
            free(frame.data);
            CompleteTxFrame(frame.completion, ret);
        }
    }

    ESP_LOGD(kTag, "TX task exiting");
    xEventGroupSetBits(event_group_, kEventTxTaskDone);
}

// Main task: handles all events (using UHCI DMA, no blocking I/O)
void UartEthModem::MainTaskRun() {
    ESP_LOGD(kTag, "Main task started (UHCI DMA mode)");

    // Initialize MRDY to high (not busy, allow slave to sleep)
    SetMrdy(MrdyLevel::High);
    working_state_.store(WorkingState::Idle);

    while (!stop_flag_.load()) {
        // Calculate next timeout based on current state
        TickType_t wait_ticks = CalculateNextTimeout();

        Event event;
        if (xQueueReceive(event_queue_, &event, wait_ticks) == pdTRUE) {
            HandleEvent(event);
        } else {
            // Timeout occurred
            HandleIdleTimeout();
        }
    }

    // Ensure we're in idle state before exiting
    if (working_state_.load() != WorkingState::Idle) {
        EnterIdleState();
    }

    ESP_LOGD(kTag, "Main task exiting");
    xEventGroupSetBits(event_group_, kEventMainTaskDone);
}

// UHCI RX callback static wrapper (called from ISR context)
bool IRAM_ATTR UartEthModem::UhciRxCallbackStatic(const UartUhci::RxEventData& data, void* user_data) {
    auto* self = static_cast<UartEthModem*>(user_data);
    BaseType_t xHigherPriorityTaskWoken = pdFALSE;

    // Send RxData event to main task with buffer pointer
    Event event = {
        .type = EventType::RxData,
        .rx_buffer = data.buffer,
    };

    xQueueSendFromISR(self->event_queue_, &event, &xHigherPriorityTaskWoken);

    return xHigherPriorityTaskWoken == pdTRUE;
}

// Start continuous DMA receive using buffer pool

// Calculate next timeout based on current working state
TickType_t UartEthModem::CalculateNextTimeout() {
    WorkingState state = working_state_.load();

    if (state == WorkingState::Idle) {
        // In idle state, wait indefinitely for events
        return portMAX_DELAY;
    }

    if (state == WorkingState::PendingActive) {
        // In pending active state, wait for SRDY low with timeout
        return pdMS_TO_TICKS(100);  // Increased from 50ms for slow slave wakeup
    }

    if (state == WorkingState::Active) {
        if (sms_prompt_active_.load()) return pdMS_TO_TICKS(100);
        // In active state, calculate remaining time until idle timeout
        int64_t now_us = esp_timer_get_time();
        int64_t elapsed_us = now_us - last_activity_time_us_;
        int64_t elapsed_ms = elapsed_us / 1000;
        int64_t remaining_ms = kIdleTimeoutMs - elapsed_ms;

        if (remaining_ms <= 0) {
            return 0;  // Already timed out
        }
        return pdMS_TO_TICKS(remaining_ms);
    }

    if (state == WorkingState::PendingIdle) {
        // In pending idle state, check SRDY periodically
        return pdMS_TO_TICKS(10);  // Check every 10ms
    }

    return portMAX_DELAY;
}

// Handle incoming event
void UartEthModem::HandleEvent(const Event& event) {
    switch (event.type) {
        case EventType::TxRequest: {
            // Master wants to send data
            WorkingState state = working_state_.load();
            if (state == WorkingState::Idle || state == WorkingState::PendingIdle) {
                // Need to wake up slave first (or ensure slave stays awake)
                // Always go through PendingActive to avoid race condition:
                // In PendingIdle, MRDY is high. Even if SRDY is low now,
                // slave could see MRDY high and start sleeping before we
                // call EnterActiveState(). So always set MRDY low first,
                // then wait for SRDY low confirmation.
                EnterPendingActiveState();
            }
            // If already Active or PendingActive, nothing to do
            break;
        }

        case EventType::SrdyLow:
            HandleSrdyLow();
            break;

        case EventType::SrdyHigh:
            HandleSrdyHigh();
            break;

        case EventType::RxData:
            HandleRxData(event.rx_buffer);
            break;

        case EventType::Stop:
            stop_flag_.store(true);
            break;

        default:
            break;
    }
}

// Handle data received via DMA buffer pool
void UartEthModem::HandleRxData(UartUhci::RxBuffer* buffer) {
    if (!buffer || buffer->size == 0) {
        if (buffer) {
            uart_uhci_.ReturnBuffer(buffer);
        }
        return;
    }

    // Ensure we're in active state
    if (working_state_.load() != WorkingState::Active) {
        EnterActiveState();
    }

    // Update activity time
    last_activity_time_us_ = esp_timer_get_time();

    uint8_t* data = buffer->data;
    size_t size = buffer->size;
    size_t offset = 0;

    // Process data, potentially multiple frames or partial frames
    while (offset < size) {
        if (reassembly_size_ == 0) {
            // Not currently reassembling, look for new frame header
            size_t remaining = size - offset;

            if (remaining < sizeof(FrameHeader)) {
                // Not enough data for header, copy to reassembly buffer
                memcpy(reassembly_buffer_, data + offset, remaining);
                reassembly_size_ = remaining;
                reassembly_expected_ = 0;  // Don't know expected size yet
                break;
            }

            // Parse header
            FrameHeader* header = reinterpret_cast<FrameHeader*>(data + offset);
            if (!header->ValidateChecksum()) {
                // Invalid header - likely end of valid data or corruption
                // Don't scan further, just discard remaining data

                break;
            }

            uint16_t payload_len = header->GetPayloadLength();
            size_t frame_size = sizeof(FrameHeader) + payload_len;

            if (frame_size > MaxRxFrameSize(header->GetType())) {
                ESP_LOGW(kTag, "Frame too large: %d bytes", frame_size);
                offset++;
                continue;
            }

            if (remaining >= frame_size) {
                // Complete frame available, process directly
                ProcessReceivedFrame(data + offset, frame_size);
                offset += frame_size;

                // Send ACK after processing complete frame
                SendAckPulse();
            } else {
                // Partial frame, copy to reassembly buffer
                memcpy(reassembly_buffer_, data + offset, remaining);
                reassembly_size_ = remaining;
                reassembly_expected_ = frame_size;
                break;
            }
        } else {
            // Currently reassembling a frame
            size_t remaining = size - offset;

            if (reassembly_expected_ == 0) {
                // Still need to determine frame size (was missing header bytes)
                size_t need_for_header = sizeof(FrameHeader) - reassembly_size_;
                size_t copy_size = std::min(remaining, need_for_header);
                memcpy(reassembly_buffer_ + reassembly_size_, data + offset, copy_size);
                reassembly_size_ += copy_size;
                offset += copy_size;

                if (reassembly_size_ >= sizeof(FrameHeader)) {
                    // Now we have the header
                    FrameHeader* header = reinterpret_cast<FrameHeader*>(reassembly_buffer_);
                    if (!header->ValidateChecksum()) {
                        reassembly_size_ = 0;
                        reassembly_expected_ = 0;
                        break;  // Stop processing this buffer
                    }
                    uint16_t payload_len = header->GetPayloadLength();
                    reassembly_expected_ = sizeof(FrameHeader) + payload_len;

                    if (reassembly_expected_ > MaxRxFrameSize(header->GetType())) {
                        ESP_LOGW(kTag, "Reassembled frame too large: %d bytes", reassembly_expected_);
                        reassembly_size_ = 0;
                        reassembly_expected_ = 0;
                        continue;
                    }
                }
                continue;
            }

            // We know the expected size, continue collecting data
            size_t need = reassembly_expected_ - reassembly_size_;
            size_t copy_size = std::min(remaining, need);

            if (reassembly_size_ + copy_size > kMaxAtFrameSize) {
                ESP_LOGW(kTag, "Reassembly buffer overflow");
                reassembly_size_ = 0;
                reassembly_expected_ = 0;
                break;
            }

            memcpy(reassembly_buffer_ + reassembly_size_, data + offset, copy_size);
            reassembly_size_ += copy_size;
            offset += copy_size;

            if (reassembly_size_ >= reassembly_expected_) {
                // Frame complete, process it
                ProcessReceivedFrame(reassembly_buffer_, reassembly_expected_);
                reassembly_size_ = 0;
                reassembly_expected_ = 0;

                // Send ACK after processing complete frame
                SendAckPulse();
            }
        }
    }

    // Return buffer to pool
    uart_uhci_.ReturnBuffer(buffer);
}

// Handle SRDY low event: Slave wants to send data or is ready to receive
void UartEthModem::HandleSrdyLow() {
    WorkingState state = working_state_.load();

    if (state == WorkingState::PendingActive) {
        // Slave acknowledged our wakeup, now enter active state

        EnterActiveState();
    } else if (state == WorkingState::Idle || state == WorkingState::PendingIdle) {
        // Slave is waking us up (slave-initiated), enter active state directly

        EnterActiveState();
    }
}

// Handle SRDY high event: Slave ACK or entering sleep
void UartEthModem::HandleSrdyHigh() {
    WorkingState state = working_state_.load();

    if (state == WorkingState::PendingIdle) {
        // Both sides are now idle, enter idle state

        EnterIdleState();  // This will configure interrupt for wakeup
    }
}

// Handle idle timeout
void UartEthModem::HandleIdleTimeout() {
    WorkingState state = working_state_.load();

    if (state == WorkingState::PendingActive) {
        // Timeout waiting for slave to wake up
        // Check if SRDY is already low (we might have missed the interrupt)
        if (IsSrdyLow()) {
            EnterActiveState();
        } else {
            // Slave not responding, signal timeout but enter active state anyway
            // (the TX will likely fail, but that's handled at higher level)
            ESP_LOGW(kTag, "Slave not responding (SRDY still high), forcing active state");
            EnterActiveState();
        }
    } else if (state == WorkingState::Active) {
        // SMS submission must finish writing its PDU before the UART sleeps.
        if (!sms_prompt_active_.load()) EnterPendingIdleState();
    } else if (state == WorkingState::PendingIdle) {
        // Check if SRDY is high
        if (!IsSrdyLow()) {
            EnterIdleState();
        }
        // If SRDY is still low, slave has data to send
        // Stay in pending idle and wait for SRDY high event
    }
}

// Enter pending active state: Master initiates wakeup, wait for slave
void UartEthModem::EnterPendingActiveState() {
    WorkingState prev_state = working_state_.load();
    if (prev_state != WorkingState::Idle && prev_state != WorkingState::PendingIdle) {
        return;  // Only valid from Idle or PendingIdle state
    }

    // Set MRDY low first to prevent slave from sleeping
    SetMrdy(MrdyLevel::Low);

    // Check if SRDY is already low (slave still active or already responded)
    // This avoids waiting for an interrupt that will never come
    if (IsSrdyLow()) {
        // Slave is already ready, go directly to active state
        EnterActiveState();
        return;
    }

    // Update state
    working_state_.store(WorkingState::PendingActive);

    // Configure SRDY interrupt to detect slave wakeup (falling edge -> low)
    ConfigureSrdyInterrupt(kSrdyInterruptForAck);
}

// Enter active working state
void UartEthModem::EnterActiveState() {
    WorkingState prev_state = working_state_.load();
    if (prev_state == WorkingState::Active) {
        // Already active, just signal in case someone is waiting
        xEventGroupSetBits(event_group_, kEventActiveState);
        return;
    }

    ESP_LOGD(kTag, "Entering active state");

    // Start DMA receive if not already running
    // (DMA keeps running during PendingIdle, so check before starting)
    if (!uart_uhci_.IsReceiving()) {
        esp_err_t ret = uart_uhci_.StartReceive();
        if (ret != ESP_OK) {
            ESP_LOGE(kTag, "Failed to start UHCI receive: %s", esp_err_to_name(ret));
        }
    }

    // Set MRDY low (busy) - may already be low from PendingActive
    SetMrdy(MrdyLevel::Low);

    // Update state
    working_state_.store(WorkingState::Active);
    last_activity_time_us_ = esp_timer_get_time();

    // Signal that active state is ready (DMA receive started)
    xEventGroupSetBits(event_group_, kEventActiveState);
}

// Enter pending idle state
void UartEthModem::EnterPendingIdleState() {
    if (working_state_.load() != WorkingState::Active) {
        return;  // Not in active state
    }

    ESP_LOGD(kTag, "Entering pending idle state");

    // Set MRDY high (not busy, allow slave to sleep)
    SetMrdy(MrdyLevel::High);

    // Update state
    working_state_.store(WorkingState::PendingIdle);
}

// Enter idle/sleep state
void UartEthModem::EnterIdleState() {
    ESP_LOGD(kTag, "Entering idle state");

    // Clear active state bit (DMA will be stopped)
    xEventGroupClearBits(event_group_, kEventActiveState);

    // Ensure MRDY is high
    SetMrdy(MrdyLevel::High);

    // Update state
    working_state_.store(WorkingState::Idle);

    // Stop DMA receive to release UHCI's NO_LIGHT_SLEEP lock
    uart_uhci_.StopReceive();

    // Configure SRDY interrupt for wakeup (low level trigger)
    ConfigureSrdyInterrupt(kSrdyInterruptForWakeup);
}

void UartEthModem::InitTaskRun() {
    ESP_LOGD(kTag, "Init task started");

    // Wait for start signal
    xEventGroupWaitBits(event_group_, kEventStart, pdTRUE, pdTRUE, portMAX_DELAY);

    if (stop_flag_.load()) {
        goto exit;
    }

    // Run initialization sequence based on mode
    {
        const esp_err_t init_ret = RunNormalModeInitSequence();
        if (init_ret != ESP_OK) {
            ESP_LOGE(kTag, "Initialization sequence failed");
            stop_flag_ = true;
            initializing_ = false;
            xEventGroupSetBits(event_group_, kEventStop);
            goto exit;
        }

        ESP_LOGD(kTag, "Initialization complete");
        initializing_ = false;

    }

exit:
    ESP_LOGD(kTag, "Init task exiting");
    xEventGroupSetBits(event_group_, kEventInitTaskDone);
}

// Enqueue TX frame for non-blocking transmission
esp_err_t UartEthModem::EnqueueTxFrame(const uint8_t* buf, size_t len) {
    // Allocate frame with header (DMA compatible memory)
    size_t total_len = sizeof(FrameHeader) + len;
    uint8_t* buffer = static_cast<uint8_t*>(heap_caps_malloc(total_len, MALLOC_CAP_DMA));
    if (!buffer) {
        ESP_LOGE(kTag, "Failed to allocate TX buffer for queue");
        return ESP_ERR_NO_MEM;
    }

    // Build header
    FrameHeader* header = reinterpret_cast<FrameHeader*>(buffer);
    *reinterpret_cast<uint32_t*>(header->raw) = 0;
    header->SetPayloadLength(len);
    header->SetSequence(seq_no_++);
    header->SetFlowControl(false);  // XON = 0 (permit to send)
    header->SetType(FrameType::kEthernet);
    header->UpdateChecksum();

    // Copy payload
    memcpy(buffer + sizeof(FrameHeader), buf, len);

    // Enqueue frame (non-blocking, no completion notification)
    TxFrame frame = {
        .data = buffer,
        .length = total_len,
        .completion = nullptr
    };
    if (xQueueSend(tx_queue_, &frame, 0) != pdTRUE) {
        ESP_LOGW(kTag, "TX queue full, dropping frame");
        free(buffer);
        return ESP_ERR_NO_MEM;  // Queue full
    }

    return ESP_OK;
}

// Send frame (public interface): enqueue and wait for completion
// All transmission goes through TxTaskRun to avoid resource contention.
esp_err_t UartEthModem::SendFrame(const uint8_t* data, size_t length, FrameType type) {
    // Allocate frame with header (DMA compatible memory)
    size_t total_len = sizeof(FrameHeader) + length;
    uint8_t* buffer = static_cast<uint8_t*>(heap_caps_malloc(total_len, MALLOC_CAP_DMA));
    if (!buffer) {
        ESP_LOGE(kTag, "Failed to allocate TX buffer");
        return ESP_ERR_NO_MEM;
    }

    // Build header
    FrameHeader* header = reinterpret_cast<FrameHeader*>(buffer);
    *reinterpret_cast<uint32_t*>(header->raw) = 0;
    header->SetPayloadLength(length);
    header->SetSequence(seq_no_++);
    header->SetFlowControl(false);  // XON = 0 (permit to send), XOFF = 1 (shall not send)
    header->SetType(type);
    header->UpdateChecksum();

    // Copy payload
    memcpy(buffer + sizeof(FrameHeader), data, length);

    auto* completion = new (std::nothrow) TxCompletion();
    if (!completion) {
        free(buffer);
        return ESP_ERR_NO_MEM;
    }
    completion->done = xSemaphoreCreateBinary();
    if (!completion->done) {
        delete completion;
        free(buffer);
        return ESP_ERR_NO_MEM;
    }
    TxFrame frame = {.data = buffer, .length = total_len, .completion = completion};
    if (xQueueSend(tx_queue_, &frame, pdMS_TO_TICKS(100)) != pdTRUE) {
        // The queue did not take ownership.
        ReleaseTxCompletion(completion);
        ReleaseTxCompletion(completion);
        free(buffer);
        return ESP_ERR_NO_MEM;
    }
    const bool completed = xSemaphoreTake(completion->done, pdMS_TO_TICKS(2000)) == pdTRUE;
    const esp_err_t result = completed ? completion->result : ESP_ERR_TIMEOUT;
    ReleaseTxCompletion(completion);
    return result;
}

// Process frame data received via DMA
void UartEthModem::ProcessReceivedFrame(uint8_t* data, size_t size) {
    if (size < sizeof(FrameHeader)) {
        return;
    }

    // Parse header from DMA buffer
    FrameHeader* header = reinterpret_cast<FrameHeader*>(data);

    // Validate checksum
    if (!header->ValidateChecksum()) {
        ESP_LOGW(kTag, "Invalid checksum, raw: %02x %02x %02x %02x",
                 header->raw[0], header->raw[1], header->raw[2], header->raw[3]);
        return;
    }

    uint16_t payload_len = header->GetPayloadLength();
    if (sizeof(FrameHeader) + payload_len > size) {
        ESP_LOGW(kTag, "Incomplete frame: expected %d, got %d",
                 sizeof(FrameHeader) + payload_len, size);
        return;
    }

    // Get payload pointer (data is in DMA buffer, need to copy for ownership)
    uint8_t* payload = data + sizeof(FrameHeader);

    // Handle frame based on type
    if (header->GetType() == FrameType::kEthernet) {
        nt26::TcpHandshakeTrace::rx(payload, payload_len);
        // For Ethernet frames, we need to copy data since HandleEthFrame takes ownership
        uint8_t* payload_copy = static_cast<uint8_t*>(malloc(payload_len));
        if (payload_copy) {
            memcpy(payload_copy, payload, payload_len);
            HandleEthFrame(payload_copy, payload_len);
        } else {
            ESP_LOGE(kTag, "Failed to allocate RX buffer");
        }
    } else if (header->GetType() == FrameType::kAtCommand) {
        // For AT responses, we can use the data in place (it will be copied in HandleAtResponse)
        HandleAtResponse(reinterpret_cast<char*>(payload), payload_len);
    }
}

void UartEthModem::HandleEthFrame(uint8_t* data, size_t length) {
    if (!handshake_done_.load()) {
        // Check for handshake ACK
        if (length >= sizeof(kHandshakeAck) && memcmp(data, kHandshakeAck, sizeof(kHandshakeAck)) == 0) {
            ESP_LOGD(kTag, "Handshake ACK received");
            handshake_done_ = true;
            xEventGroupSetBits(event_group_, kEventHandshakeDone);
        }
        free(data);
        return;
    }

    // esp_netif takes ownership of the received buffer.
    if (data_enabled_.load()) {
        esp_netif_receive(eth_netif_, data, length, nullptr);
    } else {
        free(data);
    }
}

void UartEthModem::HandleAtResponse(const char* data, size_t length) {
    std::string response(data, length);

    // Parse URC or response
    const bool incoming_hint = mypaper::board::s31::phone::observe_incoming_urc(response);
    const bool sms_hint = mypaper::board::s31::sms::observe_urc(response);
    ParseAtResponse(response);
    if (incoming_hint) ESP_LOGI("S31_PHONE", "NT26 incoming call indication received");
    if (incoming_hint || sms_hint) mypaper::board::s31::cellular_wake::notify_modem_alert();

    std::lock_guard<std::mutex> lock(at_response_mutex_);
    if (!waiting_for_at_response_) return;
    constexpr size_t max_at_response = 64 * 1024;
    if (response.size() > max_at_response - at_command_response_.size()) {
        at_command_response_ = "ERROR";
    } else {
        at_command_response_ += response;
    }
    EventBits_t bits = 0;
    if (at_reply_ == AtReply::Command) {
        if (at_command_response_.find(at_until_marker_) != std::string::npos ||
            at_command_response_.find("ERROR") != std::string::npos)
            bits = kEventAtResponse;
    } else {
        const auto reply = mypaper::board::s31::sms::parse_send_reply(
            at_command_response_, at_reply_ == AtReply::SmsSubmit ? at_until_marker_ : "+CMGS:");
        if ((at_reply_ == AtReply::SmsSubmit && reply.reference >= 0) ||
            (at_reply_ == AtReply::SmsPrompt && reply.ok))
            bits |= kEventSmsProgress;
        if (reply.error || (at_reply_ == AtReply::SmsPrompt && reply.prompt) ||
            (at_reply_ == AtReply::SmsSubmit && reply.reference >= 0 && reply.ok))
            bits |= kEventAtResponse;
    }
    if (bits & kEventAtResponse) waiting_for_at_response_ = false;
    if (bits) xEventGroupSetBits(event_group_, bits);
}

esp_err_t UartEthModem::SendAtWithRetry(const std::string& cmd, std::string& response, uint32_t timeout_ms, int max_retries) {
    esp_err_t ret = ESP_FAIL;
    for (int i = 0; i < max_retries; i++) {
        // Check stop flag before each retry
        if (stop_flag_.load()) {
            return ESP_ERR_INVALID_STATE;
        }
        ret = SendAt(cmd, response, timeout_ms);
        if (ret == ESP_OK) {
            return ESP_OK;
        }
        if (i < max_retries - 1) {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }
    return ret;
}

void UartEthModem::ParseAtResponse(const std::string& response) {
    // Parse CEREG following at_modem.cc logic
    auto cereg_pos = response.find("+CEREG:");
    if (cereg_pos != std::string::npos) {
        int n = 0, stat = 0;
        char tac[16] = {0}, ci[16] = {0};
        int act = 0;

        // Try format 1: +CEREG: n,stat,"tac","ci",act (with n parameter)
        if (sscanf(response.c_str() + cereg_pos, "+CEREG: %d,%d,\"%15[^\"]\",\"%15[^\"]\",%d", &n, &stat, tac, ci, &act) == 5) {
            cell_info_.stat = stat;
            cell_info_.tac = tac;
            cell_info_.ci = ci;
            cell_info_.act = act;
        }
        // Try format 2: +CEREG: stat,"tac","ci",act (without n parameter)
        else if (sscanf(response.c_str() + cereg_pos, "+CEREG: %d,\"%15[^\"]\",\"%15[^\"]\",%d", &stat, tac, ci, &act) == 4) {
            cell_info_.stat = stat;
            cell_info_.tac = tac;
            cell_info_.ci = ci;
            cell_info_.act = act;
        }
        // Try format 3: +CEREG: n,stat (unsolicited with n)
        else if (sscanf(response.c_str() + cereg_pos, "+CEREG: %d,%d", &n, &stat) == 2) {
            cell_info_.stat = stat;
        }
        // Try format 4: +CEREG: stat (query response)
        else if (sscanf(response.c_str() + cereg_pos, "+CEREG: %d", &stat) == 1) {
            cell_info_.stat = stat;
        }

        // Check registration status (mirrored from at_modem.cc HandleUrc logic)
        bool new_network_ready = cell_info_.stat == 1 || cell_info_.stat == 5;
        registered_.store(new_network_ready);
        if (cell_info_.stat == 2) {
            SetNetworkEvent(UartEthModemEvent::Connecting);
        } else if (cell_info_.stat == 3) {
            SetNetworkEvent(UartEthModemEvent::ErrorRegistrationDenied);
        } else if (!new_network_ready && initialized_.load() && handshake_done_.load()) {
            SetNetworkEvent(UartEthModemEvent::Disconnected);
        }
    } else if (response.find("+ECNETDEVCTL: 1") != std::string::npos) {
        // Network device ready (link up)
    } else if (response.find("+ECNETDEVCTL: 0") != std::string::npos) {
        // Network device down (link down)
    }
}

esp_err_t UartEthModem::AtDetect() {
    std::string resp;
    esp_err_t ret;
    int baud_rates[] = {2000000, 3000000};
    ret = SendAtWithRetry("AT", resp, 500, 4);
    if (ret == ESP_OK) {
        detect_baud_rate_ = config_.baud_rate;
        return ESP_OK;
    }
    for (size_t i = 0; i < sizeof(baud_rates) / sizeof(baud_rates[0]); i++){
        uart_set_baudrate(config_.uart_num, baud_rates[i]);
        ESP_LOGI(kTag, "Trying baud rate: %d", baud_rates[i]);
        ret = SendAtWithRetry("AT", resp, 500, 4);
        if (ret == ESP_OK) {
            detect_baud_rate_ = baud_rates[i];
            ESP_LOGI(kTag, "Detected baud rate: %d", detect_baud_rate_);
            return ESP_OK;
        }
    }
    return ESP_FAIL;
}

esp_err_t UartEthModem::RunNormalModeInitSequence() {
    std::string resp;
    esp_err_t ret;
    bool modem_need_reset = false;

    // Step 1: AT test
    ESP_LOGI(kTag, "Detecting modem...");
    ret = AtDetect();
    if (ret != ESP_OK) {
        ESP_LOGE(kTag, "Modem not detected");
        SetNetworkEvent(UartEthModemEvent::ErrorNoModem, "Modem not detected (AT no response)");
        return ret;
    }

    const bool baud_changed = (detect_baud_rate_ != config_.baud_rate);

    // Check and configure network settings
    ESP_LOGI(kTag, "Checking network configuration...");
    ret = SendAt("AT+ECNETCFG?", resp, 1000);
    if (ret != ESP_OK || resp.find("+ECNETCFG: \"nat\",1") == std::string::npos) {
        // First-time configuration
        ESP_LOGI(kTag, "Configuring network (first-time setup)...");
        SendAtWithRetry("AT+ECPCFG=\"usbCtrl\",1", resp, 1000, 3);
        SendAtWithRetry("AT+ECNETCFG=\"nat\",1,\"192.168.10.2\"", resp, 1000, 3);
        modem_need_reset = true;
    }

    if (baud_changed) {
        ESP_LOGI(kTag, "Setting baud rate to configured value: %d", config_.baud_rate);
        SendAt("AT+XJCFG=netPortBaudRate," + std::to_string(config_.baud_rate), resp);
        modem_need_reset = true;
    }

    if (modem_need_reset) {
        modem_need_reset = false;
        // Reset after configuration

        SendAt("AT+ECRST", resp, 500);
        if (baud_changed) {
            uart_set_baudrate(config_.uart_num, config_.baud_rate);
        }
        vTaskDelay(pdMS_TO_TICKS(1500));
        // Wait for modem to respond
        ret = SendAtWithRetry("AT", resp, 500, 20);
        if (ret != ESP_OK) {
            ESP_LOGE(kTag, "Modem not responding after reset");
            SetNetworkEvent(UartEthModemEvent::ErrorInitFailed, "Modem not responding after reset");
            return ret;
        }
    }

    ret = ConfigureSimSlot();
    if (ret != ESP_OK) {
        SetNetworkEvent(UartEthModemEvent::ErrorInitFailed, "SIM slot query/switch failed");
        return ret;
    }

    // Enter full functionality mode (CFUN=1)
    ret = SendAt("AT+CFUN=1", resp, 3000);
    if (ret != ESP_OK) {
        ESP_LOGE(kTag, "Failed to enter full functionality mode");
        SetNetworkEvent(UartEthModemEvent::ErrorInitFailed, "Failed to enter full functionality mode (CFUN=1)");
        return ret;
    }

    ESP_LOGI(kTag, "Checking SIM card...");
    if (!CheckSimCard()) {
        // Local: keep AT channel alive for SIM slot switching (see flight mode).
        ESP_LOGW(kTag, "SIM not ready, keep AT channel alive (no network)");
        QueryModemInfo();
        initialized_ = true;
        SetNetworkEvent(UartEthModemEvent::ErrorNoSim);
        return ESP_OK;
    }

    ESP_LOGI(kTag, "Querying modem info...");
    QueryModemInfo();

    ESP_LOGI(kTag, "Waiting for network registration...");
    SetNetworkEvent(UartEthModemEvent::Connecting);

    // Enable CEREG URC
    SendAt("AT+CEREG=2", resp);
    if (!WaitForRegistration(60000)) {
        if (cell_info_.stat == 3) {
            ESP_LOGE(kTag, "Registration denied");
            SetNetworkEvent(UartEthModemEvent::ErrorRegistrationDenied);
        } else {
            ESP_LOGE(kTag, "Registration timeout");
            SetNetworkEvent(UartEthModemEvent::ErrorInitFailed, "Network registration timeout");
        }
        // Local: keep AT channel alive after reg failure (align with NoSim path).
        ESP_LOGW(kTag, "Registration failed, keep AT channel alive for SIM switching");
        initialized_ = true;
        return ESP_OK;
    }

    ret = SendAt("AT+ECSCLKEX=1," + std::to_string(kModemSleepTimeoutS) + ",30", resp, 1000);
    if (ret != ESP_OK) ESP_LOGW(kTag, "Failed to configure modem sleep: %s", esp_err_to_name(ret));
    initialized_.store(true);
    ESP_LOGI(kTag, "NT26 registered for phone and SMS");
    return ESP_OK;
}

esp_err_t UartEthModem::StartDataDevice() {
    std::string resp;
    esp_err_t ret;
    int state = 0;
    if (SendAt("AT+ECNETDEVCTL?", resp, 1000) == ESP_OK) {
        sscanf(resp.c_str(), "\r\n+ECNETDEVCTL: %*d,%*d,%*d,%d", &state);
    }
    if(state == 1){
        ESP_LOGI(kTag, "Network device already started");
        handshake_done_ = true;
        xEventGroupSetBits(event_group_, kEventHandshakeDone);
    } else {
        ESP_LOGI(kTag, "Starting network device...");
        ret = SendAt("AT+ECNETDEVCTL=2,1,1", resp, 5000);
        if (ret != ESP_OK) {
            ESP_LOGE(kTag, "Failed to start network device");
            SetNetworkEvent(UartEthModemEvent::ErrorInitFailed, "Failed to start network device (ECNETDEVCTL)");
            return ret;
        }
        // Send handshake request
        ESP_LOGI(kTag, "Starting handshake...");
        ret = SendFrame(kHandshakeRequest, sizeof(kHandshakeRequest), FrameType::kEthernet);
        if (ret != ESP_OK) {
            ESP_LOGE(kTag, "Handshake failed");
            SetNetworkEvent(UartEthModemEvent::ErrorInitFailed, "Handshake request send failed");
            return ret;
        }
    }

    // Wait for handshake ACK
    auto bits = xEventGroupWaitBits(event_group_, kEventHandshakeDone | kEventStop, pdFALSE, pdFALSE, pdMS_TO_TICKS(kHandshakeTimeoutMs));
    if (bits & kEventStop) {
        ESP_LOGW(kTag, "Stop event received in WaitForHandshake");
        return ESP_ERR_INVALID_STATE;
    } else if (bits & kEventHandshakeDone) {
        ESP_LOGI(kTag, "Handshake successful");
    } else {
        ESP_LOGE(kTag, "Handshake timeout");
        SetNetworkEvent(UartEthModemEvent::ErrorInitFailed, "Handshake timeout");
        return ESP_ERR_TIMEOUT;
    }

    return ESP_OK;
}

esp_err_t UartEthModem::SetDataEnabled(bool enabled) {
    if (data_enabled_.load() == enabled) return ESP_OK;
    if (!enabled) {
        // Keep the netif object alive for the next handoff. Block Ethernet
        // input/output and stop DHCP without touching UART or the AT channel.
        data_enabled_.store(false);
        data_link_configured_.store(false);
        if (eth_netif_) {
            esp_netif_action_disconnected(eth_netif_, nullptr, 0, nullptr);
            esp_netif_action_stop(eth_netif_, nullptr, 0, nullptr);
        }
        ESP_LOGI(kTag, "NT26 IP disabled; phone and SMS remain registered");
        return ESP_OK;
    }
    if (!registered_.load() || !initialized_.load() || stop_flag_.load()) return ESP_ERR_INVALID_STATE;
    if (!eth_netif_) {
        if (!handshake_done_.load()) {
            const auto result = StartDataDevice();
            if (result != ESP_OK) return result;
        }
        const auto result = InitDataNetif();
        if (result != ESP_OK) return result;
    }
    data_enabled_.store(true);
    esp_netif_action_start(eth_netif_, nullptr, 0, nullptr);
    esp_netif_action_connected(eth_netif_, nullptr, 0, nullptr);
    if (!esp_netif_is_netif_up(eth_netif_)) {
        (void)SetDataEnabled(false);
        return ESP_ERR_INVALID_STATE;
    }
    tcpip_callback([](void*) { dns_clear_cache(); }, nullptr);
    return ESP_OK;
}

esp_err_t UartEthModem::ConfigureSimSlot() {
    std::string response;
    auto query = [&]() -> int {
        if (SendAt("AT+ECSIMCFG?", response, 3000) != ESP_OK) return -1;
        const auto key = response.find("\"SimSlot\"");
        if (key == std::string::npos) return -1;
        const auto comma = response.find(',', key);
        if (comma == std::string::npos) return -1;
        char *end = nullptr;
        const char *begin = response.c_str() + comma + 1;
        const long slot = std::strtol(begin, &end, 10);
        return end != begin && (slot == 0 || slot == 1) ? int(slot) : -1;
    };
    int slot = query();
    if (config_.sim_slot >= 0 && slot != config_.sim_slot) {
        auto result = SendAt("AT+CFUN=0", response, 8000);
        if (result != ESP_OK) return result;
        vTaskDelay(pdMS_TO_TICKS(500));
        result = SendAt("AT+ECSIMCFG=SimSlot," + std::to_string(config_.sim_slot), response, 5000);
        if (result != ESP_OK) {
            SendAt("AT+CFUN=1", response, 10000);
            return result;
        }
        vTaskDelay(pdMS_TO_TICKS(500));
        result = SendAt("AT+CFUN=1", response, 15000);
        if (result != ESP_OK) return result;
        slot = query();
        if (slot != config_.sim_slot) return ESP_ERR_INVALID_RESPONSE;
    }
    sim_slot_.store(slot);
    ESP_LOGI(kTag, "SIM slot=%d (0=external 1=internal)", slot);
    return ESP_OK;
}

bool UartEthModem::CheckSimCard() {
    std::string resp;
    for (int i = 0; i < 10; i++) {
        // Check stop flag before each iteration
        if (stop_flag_.load()) {
            ESP_LOGW(kTag, "CheckSimCard aborted due to stop flag");
            return false;
        }
        if (SendAt("AT+CPIN?", resp, 1000) == ESP_OK) {
            if (resp.find("+CPIN: READY") != std::string::npos) {
                return true;
            }
        }
        if (resp.find("+CME ERROR: 10") != std::string::npos) {
            // SIM not inserted
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    return false;
}

bool UartEthModem::WaitForRegistration(uint32_t timeout_ms) {
    std::string resp;
    uint32_t start = xTaskGetTickCount() * portTICK_PERIOD_MS;

    while (!stop_flag_.load()) {
        if (SendAt("AT+CEREG?", resp, 1000) == ESP_OK) {
            ParseAtResponse(resp);
            if (cell_info_.stat == 1 || cell_info_.stat == 5) {
                return true;
            }
            if (cell_info_.stat == 3) {
                return false;  // Registration denied
            }
        }

        uint32_t elapsed = xTaskGetTickCount() * portTICK_PERIOD_MS - start;
        if (elapsed >= timeout_ms) {
            return false;
        }

        // Log progress
        if ((elapsed / 1000) % 10 == 0) {
            ESP_LOGI(kTag, "Waiting for registration... (%lu/%lu ms)", elapsed, timeout_ms);
        }

        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    return false;
}

void UartEthModem::QueryModemInfo() {
    GetImei();
    GetIccid();
    GetModuleRevision();
    GetImsi();
    ESP_LOGI(kTag, "Modem Info - IMEI: %s, ICCID: %s, IMSI: %s, Rev: %s",
             imei_.c_str(), iccid_.c_str(), imsi_.c_str(), module_revision_.c_str());
}

// Set MRDY level
void UartEthModem::SetMrdy(MrdyLevel level) {
    bool is_low = (level == MrdyLevel::Low);
    gpio_set_level(config_.mrdy_pin, is_low ? 0 : 1);
}

// Check if SRDY is low (slave is busy/has data)
bool UartEthModem::IsSrdyLow() {
    return gpio_get_level(config_.srdy_pin) == 0;
}

// Send ACK pulse: MRDY high for 50us
void UartEthModem::SendAckPulse() {
    // MRDY: low -> high (50us) -> low
    SetMrdy(MrdyLevel::High);  // High
    esp_rom_delay_us(kAckPulseUs);
    SetMrdy(MrdyLevel::Low);   // Low (back to busy)
}

// Configure SRDY interrupt type
// for_wakeup: true = LOW_LEVEL (for light sleep wakeup), false = edge detection
void UartEthModem::ConfigureSrdyInterrupt(bool for_wakeup) {
    if (for_wakeup) {
        // LOW_LEVEL trigger for light sleep wakeup
        gpio_set_intr_type(config_.srdy_pin, GPIO_INTR_LOW_LEVEL);
    } else {
        // Use POSEDGE to detect SRDY going high (slave ACK or entering sleep)
        gpio_set_intr_type(config_.srdy_pin, GPIO_INTR_ANYEDGE);
    }
    gpio_intr_enable(config_.srdy_pin);
}

// ISR handler for SRDY pin changes
// NOTE: Must stay IRAM-safe (gpio_ll + heap pin copy + FreeRTOS FromISR only).
// GPIO ISR service 不用 ESP_INTR_FLAG_IRAM：Flash Cache off 时驱动会屏蔽本 ISR，
// 避免 Cache error；也避免长时间手动关中断导致 TX ACK timeout。
void IRAM_ATTR UartEthModem::SrdyIsrHandler(void* arg) {
    auto* self = static_cast<UartEthModem*>(arg);
    BaseType_t xHigherPriorityTaskWoken = pdFALSE;

    const gpio_num_t pin = self->srdy_pin_isr_;

    // Disable interrupt to avoid repeated triggers (IRAM-safe)
    gpio_ll_intr_disable(&GPIO, pin);

    // Determine event type based on current SRDY level (IRAM-safe)
    const int level = gpio_ll_get_level(&GPIO, pin);

    Event event;
    event.type = (level == 0) ? EventType::SrdyLow : EventType::SrdyHigh;
    event.rx_buffer = nullptr;

    xQueueSendFromISR(self->event_queue_, &event, &xHigherPriorityTaskWoken);

    // Set event group bit for SRDY high (used by WaitForSrdyAck)
    xEventGroupSetBitsFromISR(self->event_group_, kEventSrdyHigh, &xHigherPriorityTaskWoken);

    if (xHigherPriorityTaskWoken) {
        portYIELD_FROM_ISR();
    }
}

void UartEthModem::SetNetworkEvent(UartEthModemEvent event, const std::string& detail) {
    // Always update the event value
    UartEthModemEvent old_event = network_event_.exchange(event);

    if (old_event != event) {
        if (detail.empty()) {
            ESP_LOGI(kTag, "Network event: %s -> %s", GetNetworkEventName(old_event), GetNetworkEventName(event));
        } else {
            ESP_LOGI(kTag, "Network event: %s -> %s (%s)", GetNetworkEventName(old_event),
                     GetNetworkEventName(event), detail.c_str());
        }
        if (network_event_callback_) {
            network_event_callback_(event, detail);
        }
    }
}

bool UartEthModem::HasDataLink() const {
    esp_netif_ip_info_t ip{};
    return data_enabled_.load() && data_link_configured_.load() && registered_.load() && eth_netif_ &&
        esp_netif_is_netif_up(eth_netif_) && esp_netif_get_ip_info(eth_netif_, &ip) == ESP_OK && ip.ip.addr != 0;
}

void UartEthModem::ConfigureDns(const esp_netif_ip_info_t& ip) {
    esp_netif_dns_info_t main{};
    esp_netif_dns_info_t backup{};
    esp_netif_dns_info_t fallback{};
    esp_netif_get_dns_info(eth_netif_, ESP_NETIF_DNS_MAIN, &main);
    esp_netif_get_dns_info(eth_netif_, ESP_NETIF_DNS_BACKUP, &backup);
    const auto status = esp_netif_get_dns_info(eth_netif_, ESP_NETIF_DNS_FALLBACK, &fallback);
    const uint32_t public_dns = ESP_IP4TOADDR(223, 5, 5, 5);
    const auto ipv4 = [](const esp_netif_dns_info_t& dns) {
        return dns.ip.type == ESP_IPADDR_TYPE_V4 ? dns.ip.u_addr.ip4.addr : uint32_t{0};
    };
    if (status == ESP_OK && ESP_IP_IS_ANY(fallback.ip) &&
        ipv4(main) != public_dns && ipv4(backup) != public_dns) {
        esp_netif_dns_info_t candidate{};
        candidate.ip.type = ESP_IPADDR_TYPE_V4;
        candidate.ip.u_addr.ip4.addr = public_dns;
        const auto result = esp_netif_set_dns_info(eth_netif_, ESP_NETIF_DNS_FALLBACK, &candidate);
        if (result == ESP_OK) fallback = candidate;
        else ESP_LOGW(kTag, "NT26 DNS fallback setup failed: %s", esp_err_to_name(result));
    }

    const esp_ip4_addr_t main_ip{ipv4(main)};
    const esp_ip4_addr_t backup_ip{ipv4(backup)};
    const esp_ip4_addr_t fallback_ip{ipv4(fallback)};
    ESP_LOGI(kTag, "NT26 IPv4=" IPSTR " gateway=" IPSTR " DNS main=" IPSTR " backup=" IPSTR " fallback=" IPSTR,
             IP2STR(&ip.ip), IP2STR(&ip.gw), IP2STR(&main_ip), IP2STR(&backup_ip), IP2STR(&fallback_ip));
}

void UartEthModem::IpEventHandler(void* arg, esp_event_base_t event_base,
                                  int32_t event_id, void* event_data) {
    auto* self = static_cast<UartEthModem*>(arg);

    if (event_base == IP_EVENT && event_id == IP_EVENT_ETH_GOT_IP) {
        const auto *event = static_cast<ip_event_got_ip_t *>(event_data);
        if (self->stop_flag_.load() || !self->data_enabled_.load() ||
            wifi_setting_get_network_mode() != WIFI_SETTING_NETWORK_CELLULAR ||
            !event || event->esp_netif != self->eth_netif_ ||
            !event->ip_info.ip.addr) return;
        const auto result = esp_netif_set_default_netif(self->eth_netif_);
        if (result != ESP_OK) {
            self->SetNetworkEvent(UartEthModemEvent::ErrorInitFailed, "Default route failed");
            return;
        }
        self->ConfigureDns(event->ip_info);
        // Publish the DHCP link only after its route and DNS are configured.
        self->data_link_configured_.store(true);
        self->SetNetworkEvent(UartEthModemEvent::Connected);
        network_time_on_connected();
    }
}

void UartEthModem::CleanupResources(bool cleanup_data_netif) {
    // 先断开握手中断，事件队列须保留到所有中断生产者停止之后。
    DeinitGpio();
    if (cleanup_data_netif) {
        DeinitDataNetif();
    }

    // Cleanup UHCI controller
    uart_uhci_.Deinit();

    // Cleanup reassembly buffer
    if (reassembly_buffer_) {
        free(reassembly_buffer_);
        reassembly_buffer_ = nullptr;
    }
    reassembly_size_ = 0;
    reassembly_expected_ = 0;

    // Cleanup TX queue (free any pending frames)
    if (tx_queue_) {
        TxFrame frame;
        while (xQueueReceive(tx_queue_, &frame, 0) == pdTRUE) {
            if (frame.data) free(frame.data);
            CompleteTxFrame(frame.completion, ESP_ERR_INVALID_STATE);
        }
        vQueueDelete(tx_queue_);
        tx_queue_ = nullptr;
    }

    // Cleanup event queue
    if (event_queue_) {
        Event event;
        while (xQueueReceive(event_queue_, &event, 0) == pdTRUE) {
            // No dynamic data in events now
        }
        vQueueDelete(event_queue_);
        event_queue_ = nullptr;
    }

    // 释放 UART 资源。
    DeinitUart();
}
