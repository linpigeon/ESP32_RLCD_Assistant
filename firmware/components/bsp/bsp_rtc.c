/**
 * @file bsp_rtc.c
 * @brief PCF85063 实时时钟驱动。
 *
 * 寄存器（PCF85063A）：
 *   0x00 Control_1     : bit5 STOP(1=停振) bit4 12/24 bit1 CIE bit0 CAP_SEL
 *   0x01 Control_2     : bit7 AIE bit6 AF bit5 MI bit4 MF bit3 OI bit2 OF
 *                        bit1 12/24 ... bit7 是 RTCF？按 datasheet 使用
 *   0x04..0x0A         : 秒/分/时/日/月/年/星期，全部 BCD
 *   0x0B RAM / 0x0C..  : 报警、定时器
 *
 * ★ 关键点：PCF85063 的 STOP 位默认可能是 1（停振）。必须显式清零，
 *   否则写进去的时间不会走。原厂示例依赖 SensorLib，这里直接操作寄存器。
 * ★ OS（Oscillator Stop）标志在 Control_1 的 bit7：置 1 表示曾掉电，
 *   时间不可信。每次 set 之后必须清掉它。
 */

#include "bsp_rtc.h"

#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "bsp_i2c.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "pcf85063";

#define REG_CTRL1   0x00
#define REG_CTRL2   0x01
#define REG_SECOND  0x04
#define REG_MINUTE  0x05
#define REG_HOUR    0x06
#define REG_DAY     0x07
#define REG_WEEKDAY 0x08
#define REG_MONTH   0x09
#define REG_YEAR    0x0A

/* PCF85063A 数据手册寄存器位定义：
 *   Control_1 (0x00): bit 5 = STOP，bit 1 = 12_24（0=24小时制，1=12小时制）
 *                     注意 bit 7 是 EXT_TEST、bit 4 是 SR（软复位），切勿误操作
 *   Seconds   (0x04): bit 7 = OS（晶振停振/掉电完整性标志，写秒寄存器清 0 后才有效） */
#define CTRL1_12_24     (1u << 1)
#define CTRL1_STOP      (1u << 5)
#define SEC_OS          (1u << 7)

static i2c_master_dev_handle_t s_dev = NULL;
static bool s_valid = false;

/* -------------------------------------------------------------------------- */
static inline uint8_t bcd2bin(uint8_t v) { return (uint8_t)((v >> 4) * 10 + (v & 0x0F)); }
static inline uint8_t bin2bcd(uint8_t v) { return (uint8_t)(((v / 10) << 4) | (v % 10)); }

static esp_err_t reg_read(uint8_t reg, uint8_t *buf, size_t len)
{
    return i2c_master_transmit_receive(s_dev, &reg, 1, buf, len, pdMS_TO_TICKS(200));
}

static esp_err_t reg_write(uint8_t reg, const uint8_t *buf, size_t len)
{
    uint8_t tmp[8];
    if (len + 1 > sizeof(tmp)) {
        return ESP_ERR_INVALID_SIZE;
    }
    tmp[0] = reg;
    memcpy(&tmp[1], buf, len);
    return i2c_master_transmit(s_dev, tmp, len + 1, pdMS_TO_TICKS(200));
}

static esp_err_t reg_update_bits(uint8_t reg, uint8_t mask, uint8_t value)
{
    uint8_t v = 0;
    ESP_RETURN_ON_ERROR(reg_read(reg, &v, 1), TAG, "read 0x%02X", reg);
    v = (uint8_t)((v & ~mask) | (value & mask));
    return reg_write(reg, &v, 1);
}

/* -------------------------------------------------------------------------- */
int bsp_rtc_weekday(int year, int month, int day)
{
    /* Sakamoto 算法，返回 0=Sunday */
    static const int t[] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
    int y = year;
    if (month < 3) {
        y -= 1;
    }
    return (y + y / 4 - y / 100 + y / 400 + t[month - 1] + day) % 7;
}

esp_err_t bsp_rtc_init(void)
{
    if (s_dev != NULL) {
        return ESP_OK;
    }

    esp_err_t err = bsp_i2c_add_device(BSP_RTC_ADDR, 300000, &s_dev);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "挂载失败: %s", esp_err_to_name(err));
        return err;
    }

    uint8_t c1 = 0;
    uint8_t sec = 0;
    if ((err = reg_read(REG_CTRL1, &c1, 1)) != ESP_OK) {
        ESP_LOGE(TAG, "读 Control_1 失败: %s", esp_err_to_name(err));
        return err;
    }
    if ((err = reg_read(REG_SECOND, &sec, 1)) != ESP_OK) {
        ESP_LOGE(TAG, "读 Seconds 失败: %s", esp_err_to_name(err));
        return err;
    }

    s_valid = ((sec & SEC_OS) == 0) && ((c1 & CTRL1_STOP) == 0);
    ESP_LOGI(TAG, "Control_1=0x%02X Seconds=0x%02X STOP=%d OS=%d 12h=%d → 时间%s",
             c1, sec, (c1 & CTRL1_STOP) ? 1 : 0, (sec & SEC_OS) ? 1 : 0,
             (c1 & CTRL1_12_24) ? 1 : 0, s_valid ? "可信" : "不可信(曾掉电或停振)");

    /* 清 STOP 让晶振开始走时 + 清 12_24 切到 24 小时制；
     * 保留 Seconds.OS 标志直到 bsp_rtc_set() 写入可信时间时清零，
     * 避免尚未校时就重启时误判 RTC 有效。 */
    ESP_RETURN_ON_ERROR(reg_update_bits(REG_CTRL1,
                                        (uint8_t)(CTRL1_STOP | CTRL1_12_24), 0),
                        TAG, "清 STOP/12_24");
    return ESP_OK;
}

bool bsp_rtc_is_valid(void)
{
    return s_valid;
}

esp_err_t bsp_rtc_set(const bsp_rtc_time_t *t)
{
    if (s_dev == NULL || t == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    const int wd = (t->week >= 0 && t->week <= 6)
                       ? t->week
                       : bsp_rtc_weekday(t->year, t->month, t->day);

    const uint8_t buf[7] = {
        (uint8_t)(bin2bcd((uint8_t)t->second) & 0x7F), /* bit7=0 清除 Seconds.OS 掉电标志 */
        bin2bcd((uint8_t)t->minute),
        bin2bcd((uint8_t)t->hour),
        bin2bcd((uint8_t)t->day),
        bin2bcd((uint8_t)wd),
        bin2bcd((uint8_t)t->month),
        bin2bcd((uint8_t)(t->year % 100)),
    };

    esp_err_t err = reg_write(REG_SECOND, buf, sizeof(buf));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "写时间失败: %s", esp_err_to_name(err));
        return err;
    }

    /* 确保 STOP=0 且 24 小时制（OS 已随 Seconds 写入清 0） */
    err = reg_update_bits(REG_CTRL1, (uint8_t)(CTRL1_STOP | CTRL1_12_24), 0);
    if (err == ESP_OK) {
        s_valid = true;
    }
    return err;
}

esp_err_t bsp_rtc_get(bsp_rtc_time_t *out)
{
    if (s_dev == NULL || out == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t b[7] = {0};
    esp_err_t err = reg_read(REG_SECOND, b, sizeof(b));
    if (err != ESP_OK) {
        return err;
    }
    if ((b[0] & SEC_OS) != 0) {
        s_valid = false;
        return ESP_ERR_INVALID_STATE;
    }

    out->second = bcd2bin((uint8_t)(b[0] & 0x7F));
    out->minute = bcd2bin((uint8_t)(b[1] & 0x7F));
    out->hour   = bcd2bin((uint8_t)(b[2] & 0x3F));   /* 24h 模式 */
    out->day    = bcd2bin((uint8_t)(b[3] & 0x3F));
    out->week   = bcd2bin((uint8_t)(b[4] & 0x07));
    out->month  = bcd2bin((uint8_t)(b[5] & 0x1F));
    out->year   = 2000 + bcd2bin(b[6]);

    if (out->month < 1 || out->month > 12 || out->day < 1 || out->day > 31) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    return ESP_OK;
}

esp_err_t bsp_rtc_sync_from_system(void)
{
    time_t now = time(NULL);
    if (now < 1600000000) {   /* 2020-09 之前 → 系统时间还没同步 */
        return ESP_ERR_INVALID_STATE;
    }

    struct tm tm_now = {0};
    localtime_r(&now, &tm_now);

    const bsp_rtc_time_t t = {
        .year = tm_now.tm_year + 1900,
        .month = tm_now.tm_mon + 1,
        .day = tm_now.tm_mday,
        .hour = tm_now.tm_hour,
        .minute = tm_now.tm_min,
        .second = tm_now.tm_sec,
        .week = tm_now.tm_wday,
    };
    esp_err_t err = bsp_rtc_set(&t);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "已用系统时间校准 RTC: %04d-%02d-%02d %02d:%02d:%02d",
                 t.year, t.month, t.day, t.hour, t.minute, t.second);
    }
    return err;
}

esp_err_t bsp_rtc_load_into_system(void)
{
    bsp_rtc_time_t t = {0};
    ESP_RETURN_ON_ERROR(bsp_rtc_get(&t), TAG, "读 RTC");

    if (t.year < 2020 || t.year > 2099) {
        ESP_LOGW(TAG, "RTC 年份异常 (%d)，忽略", t.year);
        return ESP_ERR_INVALID_RESPONSE;
    }

    struct tm tm_set = {
        .tm_year = t.year - 1900,
        .tm_mon = t.month - 1,
        .tm_mday = t.day,
        .tm_hour = t.hour,
        .tm_min = t.minute,
        .tm_sec = t.second,
        .tm_isdst = -1,
    };
    const time_t secs = mktime(&tm_set);
    if (secs <= 0) {
        return ESP_ERR_INVALID_ARG;
    }
    struct timeval tv = { .tv_sec = secs, .tv_usec = 0 };
    settimeofday(&tv, NULL);

    ESP_LOGI(TAG, "系统时间已由 RTC 起钟: %04d-%02d-%02d %02d:%02d:%02d",
             t.year, t.month, t.day, t.hour, t.minute, t.second);
    return ESP_OK;
}
