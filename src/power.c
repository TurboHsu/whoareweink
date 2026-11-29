#include "power.h"
#include "epd_drv.h"
#include "settings.h"

#include "calendar.h"
#include "carousel.h"
#include "ble_svc.h"
#include "ota_web.h"
#include "driver/gpio.h"
#include "soc/soc_caps.h"
#if SOC_PM_SUPPORT_EXT0_WAKEUP
#include "driver/rtc_io.h"
#endif
#include "esp_adc/adc_oneshot.h"
#include "esp_attr.h"
#include "esp_idf_version.h"
#include "esp_pm.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>

static const char *TAG = "power";

#define AUTO_WAKE_WINDOW_S 180   /* 定时唤醒后等人的窗口（秒） */
#define MIN_ARM_S           30   /* 定时器兜底下限：避免到期未处理成功时 1 秒一醒 */

/* 电池分压 470k:100k => Vbat = Vpin * (470k+100k)/100k = Vpin * 5.7。 */
#define BAT_DIV_NUM        570
#define BAT_DIV_DEN        100
#define BAT_ADC_MAX        4095
#define BAT_FULLSCALE_MV   3100   /* 12dB 满量程，按板实测标定 */
/* 未连接判定：单节锂电物理范围 + 连续有效次数（见 power_battery_mv）。 */
#define BAT_MV_MIN         2400
#define BAT_MV_MAX         4600

static adc_oneshot_unit_handle_t s_adc;
static TickType_t s_last_activity;
static bool s_auto_wake = false;
static esp_pm_lock_handle_t s_pm_lock = NULL;
static bool s_smart_sleeping = false;
static int64_t s_sleep_enter_us = 0;

/* 跨深睡计时三件套（RTC 慢时钟域，深睡保留、掉电由 IDF 清零）。见 power.h 说明。 */
RTC_DATA_ATTR static uint32_t s_mono_s;       /* 已入账的单调秒数 */
RTC_DATA_ATTR static uint32_t s_armed_s;      /* 上次入睡武装的定时秒数 */
RTC_DATA_ATTR static uint32_t s_hotspot_at_s; /* 上次「开热点等人」的时刻 */

static uint32_t get_wakeup_causes_bitmap(void)
{
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 5, 0)
    return esp_sleep_get_wakeup_causes();
#else
    return (1u << (uint32_t)esp_sleep_get_wakeup_cause());
#endif
}

void power_init(void)
{
    /* 定时唤醒 = 睡掉了 s_armed_s，把它折进累加器；其他唤醒源（按键 / 上电）不补。
       必须在任何节奏查询之前完成，所以放在 power_init 开头。 */
    if (get_wakeup_causes_bitmap() & (1u << ESP_SLEEP_WAKEUP_TIMER)) {
        s_mono_s += s_armed_s;
        s_armed_s = 0;
    }

    /* 唤醒按键已禁用（不安装外置唤醒键，不做 GPIO/EXT0 配置） */

    /* 电池 ADC 使用 ADC1（ADC2 与 WiFi 共用，不可用）。
       ESP32-S3: GPIO2 = ADC1_CH1；ESP32-C3: GPIO0 = ADC1_CH0。 */
    adc_oneshot_unit_init_cfg_t u = {
        .unit_id = ADC_UNIT_1,
        .ulp_mode = ADC_ULP_MODE_DISABLE,
    };
    ESP_ERROR_CHECK(adc_oneshot_new_unit(&u, &s_adc));
    adc_oneshot_chan_cfg_t c = {
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_12,
    };
    ESP_ERROR_CHECK(adc_oneshot_config_channel(s_adc, EPD_BAT_ADC_CHAN, &c));

    /* 配置 Auto Light Sleep + BLE Modem Sleep */
#if CONFIG_PM_ENABLE
#if defined(CONFIG_IDF_TARGET_ESP32C3)
    const int max_mhz = 160;
#else
    const int max_mhz = 240;
#endif
    esp_pm_config_t pm_cfg = {
        .max_freq_mhz = max_mhz,
        .min_freq_mhz = 40,
        .light_sleep_enable = true,
    };
    esp_err_t pm_err = esp_pm_configure(&pm_cfg);
    ESP_LOGI(TAG, "[PM] esp_pm_configure(max=%dMHz, min=40MHz, light_sleep=ON) -> %s",
             max_mhz, esp_err_to_name(pm_err));
    if (esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "moink_active", &s_pm_lock) == ESP_OK) {
        esp_pm_lock_acquire(s_pm_lock);
        s_smart_sleeping = false;
        ESP_LOGI(TAG, "[PM] initial state=ACTIVE (PM lock held, 60s grace window)");
    }
#endif

    power_activity();
}

void power_smart_wake(const char *reason)
{
    power_activity();
    if (!s_smart_sleeping) return;
    s_smart_sleeping = false;
#if CONFIG_PM_ENABLE
    if (s_pm_lock) esp_pm_lock_acquire(s_pm_lock);
#endif
    int64_t slept_ms = (esp_timer_get_time() - s_sleep_enter_us) / 1000;
    ESP_LOGI(TAG, "[PM] >>> WAKE -> ACTIVE (reason=%s, stayed in SMART_SLEEP for %lld ms)",
             reason ? reason : "activity", (long long)slept_ms);
#if CONFIG_PM_PROFILING
    esp_pm_dump_locks(stdout);
#endif
    ble_svc_set_slow_adv(false);
}

void power_smart_sleep(void)
{
    if (s_smart_sleeping) return;
    s_smart_sleeping = true;
    s_sleep_enter_us = esp_timer_get_time();
    ble_svc_set_slow_adv(true);
    ESP_LOGI(TAG, "[PM] <<< IDLE %lus -> ENTERING SMART_SLEEP (BLE slow adv 500ms, releasing PM lock)",
             (unsigned long)power_idle_s());
#if CONFIG_PM_ENABLE
    if (s_pm_lock) esp_pm_lock_release(s_pm_lock);
#endif
}

bool power_is_smart_sleeping(void)
{
    return s_smart_sleeping;
}

void power_activity(void)
{
    s_last_activity = xTaskGetTickCount();
}

uint32_t power_idle_s(void)
{
    return (uint32_t)((xTaskGetTickCount() - s_last_activity) / configTICK_RATE_HZ);
}

void power_set_auto_wake(bool v) { s_auto_wake = v; }
bool power_auto_wake(void) { return s_auto_wake; }

uint32_t power_wakeup_causes(void)
{
    return get_wakeup_causes_bitmap();
}

uint32_t power_mono_s(void)
{
    return s_mono_s + (uint32_t)(esp_timer_get_time() / 1000000);
}

uint32_t power_hotspot_in_s(void)
{
    uint32_t itv = settings_get()->wake_s;
    if (itv == 0) return 0;
    uint32_t el = power_mono_s() - s_hotspot_at_s;
    return (el >= itv) ? 1 : (itv - el);
}

void power_mark_hotspot_wake(void)
{
    if (settings_get()->wake_s > 0) s_hotspot_at_s = power_mono_s();
}

uint32_t power_next_wake_s(void)
{
    uint32_t cad[3] = { power_hotspot_in_s(), carousel_next_in_s(), calendar_next_in_s() };
    uint32_t best = 0;
    for (int i = 0; i < 3; i++)
        if (cad[i] && (best == 0 || cad[i] < best)) best = cad[i];
    return best;
}

bool power_should_sleep(void)
{
    /* 按键休眠/唤醒已禁用：保持常驻在线，随时可通过 BLE 连接 */
    return false;
}

void power_enter_deep_sleep(void)
{
    /* R1.5.4：睡 = 一次彻底重启。新镜像还没自证就睡下，下次开机 bootloader
       会把它标 ABORTED 永久回滚（R1.5.3 定时自醒路径实机踩过），所以睡前必须
       把确认窗口结掉。已确认时这里是空操作。 */
    ota_web_confirm_flush();
    ble_svc_stop();
    epd_panel_deep_sleep();

    /* 唤醒按键已禁用：不配置 EXT0/GPIO 唤醒源 */

    /* 各独立节奏取最小：谁先到期谁醒，醒来只做到期的那件事。
       先把本次清醒时长折进累加器，再记下武装秒数供下次开机补账。 */
    s_mono_s = power_mono_s();
    uint32_t arm_s = power_next_wake_s();
    if (arm_s > 0 && arm_s < MIN_ARM_S) arm_s = MIN_ARM_S;  /* 到期却没处理成功时别 1 秒一醒 */
    s_armed_s = arm_s;
    if (arm_s > 0) {
        esp_sleep_enable_timer_wakeup((uint64_t)arm_s * 1000000ULL);
    }

    ESP_LOGI(TAG, "deep sleep (btn GPIO%d low, timer %lus)",
             EPD_PIN_WAKE_BTN, (unsigned long)arm_s);
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_deep_sleep_start();
}

int power_battery_mv(void)
{
    /* 电池未连接检测：ADC 引脚悬空时读数靠杂散耦合乱漂（实测 3.2/3.3/17.6V 交替，
       17.6V 即漂到接近满量程的换算值）。单次采样无法区分，用跨请求状态机：
       读数必须落在单节锂电物理范围内，且连续 3 次 /api/info 轮询都有效才显示；
       任一次超范围立即清零 → 页面显示「未连接」。真电池接上后轮询 2~3 次即出电压。 */
    static int s_valid = 0;

    int raw = 0;
    if (adc_oneshot_read(s_adc, EPD_BAT_ADC_CHAN, &raw) != ESP_OK) { s_valid = 0; return -1; }
    int mv = raw * BAT_FULLSCALE_MV / BAT_ADC_MAX * BAT_DIV_NUM / BAT_DIV_DEN;

    if (mv < BAT_MV_MIN || mv > BAT_MV_MAX) { s_valid = 0; return -1; }
    if (++s_valid < 3) return -1;
    return mv;
}
