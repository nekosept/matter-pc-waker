#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

#include "driver/gpio.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#include "tinyusb.h"
#include "class/hid/hid_device.h"

#include <esp_matter.h>
#include <esp_matter_core.h>
#include <esp_matter_endpoint.h>
#include <app/server/Server.h>
#include <setup_payload/OnboardingCodesUtil.h>
#include <setup_payload/QRCodeSetupPayloadGenerator.h>

using namespace esp_matter;
using namespace esp_matter::attribute;
using namespace esp_matter::endpoint;
using namespace chip::app::Clusters;

static const char *TAG = "usb_waker";

/* Seeed XIAO ESP32S3 onboard pins */
#define WAKE_BUTTON_GPIO          GPIO_NUM_0   /* Onboard BOOT button, active low */
#define STATUS_LED_GPIO           GPIO_NUM_21  /* Onboard user LED (orange), active low */
#define FACTORY_RESET_HOLD_MS     5000         /* Hold BOOT >= 5s to factory reset Matter */
#define MATTER_AUTO_OFF_DELAY_MS  500          /* Momentary switch auto-reset delay */

/* USB HID interface & descriptor definitions */
#define TUSB_DESC_TOTAL_LEN (TUD_CONFIG_DESC_LEN + CFG_TUD_HID * TUD_HID_DESC_LEN)

/*
 * Standard Boot Keyboard HID Report Descriptor.
 * SECURITY HARD CONSTRAINT:
 * This firmware ONLY exposes USB Remote Wakeup (tud_remote_wakeup).
 * It NEVER sends keyboard keystrokes / HID input reports (no arbitrary typing / BadUSB).
 */
static const uint8_t hid_report_descriptor[] = {
    TUD_HID_REPORT_DESC_KEYBOARD()
};

static const tusb_desc_device_t hid_device_descriptor = {
    .bLength            = sizeof(tusb_desc_device_t),
    .bDescriptorType    = TUSB_DESC_DEVICE,
    .bcdUSB             = 0x0200,
    .bDeviceClass       = 0x00,
    .bDeviceSubClass    = 0x00,
    .bDeviceProtocol    = 0x00,
    .bMaxPacketSize0    = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor           = 0x303A, /* Espressif VID */
    .idProduct          = 0x4005, /* Custom PID for ESP32-S3 USB Wakeup HID */
    .bcdDevice          = 0x0200, /* Stage 2: Matter + USB HID Wakeup */
    .iManufacturer      = 0x01,
    .iProduct           = 0x02,
    .iSerialNumber      = 0x03,
    .bNumConfigurations = 0x01,
};

static const char *hid_string_descriptor[5] = {
    (const char[]){0x09, 0x04},     /* 0: Supported language is English (0x0409) */
    "Seeed XIAO ESP32S3",           /* 1: Manufacturer */
    "ESP32-S3 USB Wakeup HID",      /* 2: Product */
    "XIAO-S3-WAKER-01",             /* 3: Serial */
    "USB Wakeup Keyboard",          /* 4: HID Interface */
};

static const uint8_t hid_configuration_descriptor[] = {
    /*
     * Config 1, 1 interface, string index 0, total length,
     * bmAttributes = Remote Wakeup enabled (0x80 | 0x20 = 0xA0),
     * MaxPower = 100 mA.
     */
    TUD_CONFIG_DESCRIPTOR(1, 1, 0, TUSB_DESC_TOTAL_LEN,
                          TUSB_DESC_CONFIG_ATT_REMOTE_WAKEUP, 100),

    /*
     * Interface 0, string index 4, Boot Keyboard protocol,
     * Report descriptor length, EP IN 0x81, 16-byte buffer, 10 ms polling interval.
     */
    TUD_HID_DESCRIPTOR(0, 4, HID_ITF_PROTOCOL_KEYBOARD,
                       sizeof(hid_report_descriptor), 0x81, 16, 10),
};

/* USB state flags updated by TinyUSB callbacks */
static volatile bool s_usb_mounted = false;
static volatile bool s_usb_suspended = false;
static volatile bool s_remote_wakeup_en = false;

/* Matter state flags & wakeup trigger request */
static volatile bool s_matter_commissioning = false;
static volatile bool s_matter_commissioned = false;
static volatile bool s_wake_requested = false;
static uint16_t s_wake_endpoint_id = 0;

/* ---------------- TinyUSB Device & HID Callbacks (C linkage) ---------------- */

extern "C" {

uint8_t const *tud_hid_descriptor_report_cb(uint8_t instance)
{
    (void)instance;
    return hid_report_descriptor;
}

uint16_t tud_hid_get_report_cb(uint8_t instance,
                               uint8_t report_id,
                               hid_report_type_t report_type,
                               uint8_t *buffer,
                               uint16_t reqlen)
{
    (void)instance;
    (void)report_id;
    (void)report_type;
    (void)buffer;
    (void)reqlen;
    return 0;
}

void tud_hid_set_report_cb(uint8_t instance,
                           uint8_t report_id,
                           hid_report_type_t report_type,
                           uint8_t const *buffer,
                           uint16_t bufsize)
{
    /* Host LED status reports (Num/Caps/Scroll Lock) are safely ignored. */
    (void)instance;
    (void)report_id;
    (void)report_type;
    (void)buffer;
    (void)bufsize;
}

void tud_mount_cb(void)
{
    s_usb_mounted = true;
    s_usb_suspended = false;
    s_remote_wakeup_en = false;
    ESP_LOGI(TAG, "USB mounted by host");
}

void tud_umount_cb(void)
{
    s_usb_mounted = false;
    s_usb_suspended = false;
    s_remote_wakeup_en = false;
    ESP_LOGI(TAG, "USB unmounted");
}

void tud_suspend_cb(bool remote_wakeup_en)
{
    s_usb_suspended = true;
    s_remote_wakeup_en = remote_wakeup_en;
    ESP_LOGI(TAG, "USB suspended (remote_wakeup_en=%s)",
             remote_wakeup_en ? "true" : "false");
}

void tud_resume_cb(void)
{
    s_usb_suspended = false;
    ESP_LOGI(TAG, "USB resumed");
}

} /* extern "C" */

/* ---------------- Board GPIO & LED Helpers ---------------- */

static void led_set(bool on)
{
    /* XIAO ESP32S3 onboard LED on GPIO21 is active-low */
    gpio_set_level(STATUS_LED_GPIO, on ? 0 : 1);
}

static void led_blink(int count, int on_ms, int off_ms)
{
    for (int i = 0; i < count; i++) {
        led_set(true);
        vTaskDelay(pdMS_TO_TICKS(on_ms));
        led_set(false);
        vTaskDelay(pdMS_TO_TICKS(off_ms));
    }
}

static void init_board_gpio(void)
{
    const gpio_config_t btn_cfg = {
        .pin_bit_mask = (1ULL << WAKE_BUTTON_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&btn_cfg));

    const gpio_config_t led_cfg = {
        .pin_bit_mask = (1ULL << STATUS_LED_GPIO),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&led_cfg));
    led_set(false);
}

/* ---------------- Authorized Wakeup Action ---------------- */

static void trigger_usb_remote_wakeup(const char *source)
{
    if (!tud_suspended()) {
        ESP_LOGI(TAG, "Wake triggered (%s), but host USB is not suspended", source);
        led_blink(1, 60, 60);
        return;
    }

    if (!s_remote_wakeup_en) {
        ESP_LOGW(TAG, "Wake triggered (%s), but host suspended USB WITHOUT Remote Wakeup authorization", source);
        led_blink(1, 500, 100);
        return;
    }

    ESP_LOGI(TAG, "Wake triggered (%s): sending USB Remote Wakeup resume signal", source);
    bool ok = tud_remote_wakeup();
    if (ok) {
        led_blink(3, 70, 70);
    } else {
        ESP_LOGW(TAG, "tud_remote_wakeup() returned false");
        led_blink(2, 250, 100);
    }
}

/* ---------------- Matter Callbacks & Auto-Off Reset ---------------- */

static void matter_auto_off_timer_cb(chip::System::Layer *layer, void *app_state)
{
    (void)layer;
    (void)app_state;

    if (s_wake_endpoint_id == 0) {
        return;
    }

    esp_matter_attr_val_t off_val = esp_matter_bool(false);
    esp_err_t err = attribute::update(s_wake_endpoint_id, OnOff::Id, OnOff::Attributes::OnOff::Id, &off_val);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to auto-reset Matter OnOff attribute to Off: %s", esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "Matter OnOff switch auto-reset to Off (momentary action complete)");
    }
}

static esp_err_t app_attribute_update_cb(attribute::callback_type_t type,
                                         uint16_t endpoint_id,
                                         uint32_t cluster_id,
                                         uint32_t attribute_id,
                                         esp_matter_attr_val_t *val,
                                         void *priv_data)
{
    (void)priv_data;

    if (type == attribute::POST_UPDATE &&
        endpoint_id == s_wake_endpoint_id &&
        cluster_id == OnOff::Id &&
        attribute_id == OnOff::Attributes::OnOff::Id &&
        val != nullptr &&
        val->type == ESP_MATTER_VAL_TYPE_BOOLEAN) {

        if (val->val.b) {
            /*
             * Authorized Matter On command -> schedule the exact same USB Remote Wakeup
             * action as the onboard BOOT button, then auto-reset OnOff back to Off.
             */
            ESP_LOGI(TAG, "Matter On received on endpoint %u -> requesting USB Remote Wakeup", endpoint_id);
            s_wake_requested = true;

            chip::DeviceLayer::SystemLayer().StartTimer(
                chip::System::Clock::Milliseconds32(MATTER_AUTO_OFF_DELAY_MS),
                matter_auto_off_timer_cb,
                nullptr);
        } else {
            /* Off does nothing (momentary wakeup button semantics). */
            ESP_LOGI(TAG, "Matter Off received on endpoint %u (no-op)", endpoint_id);
        }
    }

    return ESP_OK;
}

static esp_err_t app_identification_cb(identification::callback_type_t type,
                                       uint16_t endpoint_id,
                                       uint8_t effect_id,
                                       uint8_t effect_variant,
                                       void *priv_data)
{
    (void)type;
    (void)endpoint_id;
    (void)effect_id;
    (void)effect_variant;
    (void)priv_data;
    ESP_LOGI(TAG, "Matter Identify callback triggered");
    return ESP_OK;
}

static void app_event_cb(const ChipDeviceEvent *event, intptr_t arg)
{
    (void)arg;
    switch (event->Type) {
    case chip::DeviceLayer::DeviceEventType::kCommissioningWindowOpened:
        s_matter_commissioning = true;
        ESP_LOGI(TAG, "Matter commissioning window opened (BLE advertising)");
        break;
    case chip::DeviceLayer::DeviceEventType::kCommissioningWindowClosed:
        s_matter_commissioning = false;
        ESP_LOGI(TAG, "Matter commissioning window closed");
        break;
    case chip::DeviceLayer::DeviceEventType::kCommissioningComplete:
        s_matter_commissioning = false;
        s_matter_commissioned = true;
        ESP_LOGI(TAG, "Matter commissioning complete!");
        break;
    case chip::DeviceLayer::DeviceEventType::kFabricCommitted:
        s_matter_commissioned = true;
        ESP_LOGI(TAG, "Matter fabric committed");
        break;
    case chip::DeviceLayer::DeviceEventType::kFabricRemoved:
        if (chip::Server::GetInstance().GetFabricTable().FabricCount() == 0) {
            s_matter_commissioned = false;
            ESP_LOGI(TAG, "All Matter fabrics removed");
        }
        break;
    case chip::DeviceLayer::DeviceEventType::kWiFiConnectivityChange:
        if (event->WiFiConnectivityChange.Result == chip::DeviceLayer::kConnectivity_Established) {
            /* Disable Wi-Fi modem sleep on USB power so mDNS/IPv6 multicast is never missed */
            esp_wifi_set_ps(WIFI_PS_NONE);
            ESP_LOGI(TAG, "Wi-Fi connected -> WIFI_PS_NONE applied");
        }
        break;
    default:
        break;
    }
}

/* ---------------- Board Polling & Status LED Task ---------------- */

static void board_loop_task(void *pvParameters)
{
    (void)pvParameters;

    bool prev_btn_pressed = false;
    uint32_t btn_hold_ms = 0;
    bool factory_reset_triggered = false;
    uint32_t tick_ms = 0;
    const uint32_t loop_period_ms = 20;

    while (1) {
        /* 1. Handle Matter-triggered wakeup request on this dedicated task */
        if (s_wake_requested) {
            s_wake_requested = false;
            trigger_usb_remote_wakeup("Matter On");
        }

        /* 2. Handle onboard BOOT button: short press = wake, long hold >= 5s = factory reset */
        bool btn_pressed = (gpio_get_level(WAKE_BUTTON_GPIO) == 0);
        if (btn_pressed) {
            if (!prev_btn_pressed) {
                btn_hold_ms = 0;
                factory_reset_triggered = false;
            } else {
                btn_hold_ms += loop_period_ms;
                if (!factory_reset_triggered && btn_hold_ms >= FACTORY_RESET_HOLD_MS) {
                    factory_reset_triggered = true;
                    ESP_LOGW(TAG, "BOOT button held >= 5s -> Matter factory reset!");
                    led_blink(6, 50, 50);
                    esp_matter::factory_reset();
                }
            }
        } else if (prev_btn_pressed) {
            if (!factory_reset_triggered && btn_hold_ms >= 30 && btn_hold_ms < 2000) {
                trigger_usb_remote_wakeup("BOOT button");
            }
            btn_hold_ms = 0;
        }
        prev_btn_pressed = btn_pressed;

        /* 3. Status LED patterns */
        tick_ms += loop_period_ms;
        if (s_matter_commissioning || !s_matter_commissioned) {
            /* Waiting for Apple Home Matter pairing: distinct double-blink every 1.6s */
            uint32_t phase = tick_ms % 1600;
            bool on = (phase < 100) || (phase >= 220 && phase < 320);
            led_set(on);
        } else if (!s_usb_mounted) {
            /* Commissioned, but USB not mounted yet: steady blink every 400ms */
            led_set((tick_ms % 400) < 100);
        } else if (!s_usb_suspended) {
            /* Commissioned & USB active: brief heartbeat every 2000ms */
            led_set((tick_ms % 2000) < 80);
        } else if (s_remote_wakeup_en) {
            /* Commissioned & USB suspended with Remote Wakeup armed: tiny pulse every 4000ms */
            led_set((tick_ms % 4000) < 30);
        } else {
            /* Suspended without Remote Wakeup authorization: LED off */
            led_set(false);
        }

        vTaskDelay(pdMS_TO_TICKS(loop_period_ms));
    }
}

/* ---------------- Main Entry ---------------- */

extern "C" void app_main(void)
{
    ESP_LOGI(TAG, "ESP32-S3 USB HID + Matter Wakeup Stage 2 starting");

    /* 1. Initialize NVS (required by Wi-Fi, BLE, and Matter) */
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    /* 2. Initialize board GPIO (BOOT button + user LED) */
    init_board_gpio();

    /* 3. Install TinyUSB pure HID Keyboard driver with Remote Wakeup BEFORE Matter starts */
    const tinyusb_config_t tusb_cfg = {
        .device_descriptor = &hid_device_descriptor,
        .string_descriptor = hid_string_descriptor,
        .string_descriptor_count = sizeof(hid_string_descriptor) / sizeof(hid_string_descriptor[0]),
        .external_phy = false,
        .configuration_descriptor = hid_configuration_descriptor,
    };
    ESP_ERROR_CHECK(tinyusb_driver_install(&tusb_cfg));
    ESP_LOGI(TAG, "TinyUSB HID Keyboard driver installed with Remote Wakeup enabled");

    /* 4. Create Matter Node & On/Off Plug-in Unit Endpoint (shows as clickable switch in Apple Home) */
    node::config_t node_config;
    node_t *node = node::create(&node_config, app_attribute_update_cb, app_identification_cb);
    if (node == nullptr) {
        ESP_LOGE(TAG, "Failed to create Matter node");
        abort();
    }

    on_off_plug_in_unit::config_t plug_config;
    plug_config.on_off.on_off = false;
    plug_config.on_off_lighting.start_up_on_off = nullptr;

    endpoint_t *endpoint = on_off_plug_in_unit::create(node, &plug_config, ENDPOINT_FLAG_NONE, nullptr);
    if (endpoint == nullptr) {
        ESP_LOGE(TAG, "Failed to create Matter On/Off endpoint");
        abort();
    }
    s_wake_endpoint_id = endpoint::get_id(endpoint);
    ESP_LOGI(TAG, "Matter On/Off Wakeup endpoint created with endpoint_id=%u", s_wake_endpoint_id);

    /* 5. Start Matter stack (Wi-Fi credentials provisioned via Apple Home BLE commissioning) */
    err = esp_matter::start(app_event_cb);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start Matter stack: %s", esp_err_to_name(err));
        abort();
    }

    /* Disable Wi-Fi modem sleep (board is USB-powered) for reliable Apple Home reachability */
    esp_wifi_set_ps(WIFI_PS_NONE);

    s_matter_commissioned = (chip::Server::GetInstance().GetFabricTable().FabricCount() > 0);
    s_matter_commissioning = !s_matter_commissioned;

    /* Print onboarding QR & manual pairing code to UART0 log */
    PrintOnboardingCodes(chip::RendezvousInformationFlags(chip::RendezvousInformationFlag::kBLE));

    /* 6. Start board button & LED task */
    xTaskCreate(board_loop_task, "board_loop", 4096, nullptr, 5, nullptr);
}
