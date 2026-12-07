/**
 * @file lunar.c
 * @brief 农历换算与节日表（算法与表来自 LVGL 的 lv_calendar_chinese.c，
 *        那份代码要开 LV_USE_CALENDAR 才编译，本工程没开，所以这里单独实现）。
 *
 * 表项编码（每年一个 uint32）：
 *   bit[ 6: 0]  春节距 1 月 1 日的天数 - 1；若 bit[6:5] == 1 则不加 31
 *   bit[16: 7]  12 或 13 个月的月大小，1 = 30 天，0 = 29 天（0x80000 >> (月序-1)）
 *   bit[23:20]  闰月月份，0 = 无闰月
 *
 * 验证方式：tools/lunar.py 里有一份同样的 Python 实现，带 --selftest，
 * 用已知的春节/中秋/重阳日期做交叉校验；改表或改算法请两边一起跑。
 */

#include "lunar.h"

#include <math.h>
#include <string.h>

#define LUNAR_FIRST_YEAR  1901
#define LUNAR_LAST_YEAR   2099
#define LUNAR_TABLE_LEN   (LUNAR_LAST_YEAR - LUNAR_FIRST_YEAR + 1)

/* 1901..2099 除夕/春节数据表（与 LVGL lv_calendar_chinese.c 完全一致） */
static const uint32_t k_lunar_table[LUNAR_TABLE_LEN] = {
    0x04AE53, 0x0A5748, 0x5526BD, 0x0D2650, 0x0D9544, 0x46AAB9, 0x056A4D, 0x09AD42, 0x24AEB6, 0x04AE4A, /* 1901-1910 */
    0x6A4DBE, 0x0A4D52, 0x0D2546, 0x5D52BA, 0x0B544E, 0x0D6A43, 0x296D37, 0x095B4B, 0x749BC1, 0x049754, /* 1911-1920 */
    0x0A4B48, 0x5B25BC, 0x06A550, 0x06D445, 0x4ADAB8, 0x02B64D, 0x095742, 0x2497B7, 0x04974A, 0x664B3E, /* 1921-1930 */
    0x0D4A51, 0x0EA546, 0x56D4BA, 0x05AD4E, 0x02B644, 0x393738, 0x092E4B, 0x7C96BF, 0x0C9553, 0x0D4A48, /* 1931-1940 */
    0x6DA53B, 0x0B554F, 0x056A45, 0x4AADB9, 0x025D4D, 0x092D42, 0x2C95B6, 0x0A954A, 0x7B4ABD, 0x06CA51, /* 1941-1950 */
    0x0B5546, 0x555ABB, 0x04DA4E, 0x0A5B43, 0x352BB8, 0x052B4C, 0x8A953F, 0x0E9552, 0x06AA48, 0x6AD53C, /* 1951-1960 */
    0x0AB54F, 0x04B645, 0x4A5739, 0x0A574D, 0x052642, 0x3E9335, 0x0D9549, 0x75AABE, 0x056A51, 0x096D46, /* 1961-1970 */
    0x54AEBB, 0x04AD4F, 0x0A4D43, 0x4D26B7, 0x0D254B, 0x8D52BF, 0x0B5452, 0x0B6A47, 0x696D3C, 0x095B50, /* 1971-1980 */
    0x049B45, 0x4A4BB9, 0x0A4B4D, 0xAB25C2, 0x06A554, 0x06D449, 0x6ADA3D, 0x0AB651, 0x093746, 0x5497BB, /* 1981-1990 */
    0x04974F, 0x064B44, 0x36A537, 0x0EA54A, 0x86B2BF, 0x05AC53, 0x0AB647, 0x5936BC, 0x092E50, 0x0C9645, /* 1991-2000 */
    0x4D4AB8, 0x0D4A4C, 0x0DA541, 0x25AAB6, 0x056A49, 0x7AADBD, 0x025D52, 0x092D47, 0x5C95BA, 0x0A954E, /* 2001-2010 */
    0x0B4A43, 0x4B5537, 0x0AD54A, 0x955ABF, 0x04BA53, 0x0A5B48, 0x652BBC, 0x052B50, 0x0A9345, 0x474AB9, /* 2011-2020 */
    0x06AA4C, 0x0AD541, 0x24DAB6, 0x04B64A, 0x69573D, 0x0A4E51, 0x0D2646, 0x5E933A, 0x0D534D, 0x05AA43, /* 2021-2030 */
    0x36B537, 0x096D4B, 0xB4AEBF, 0x04AD53, 0x0A4D48, 0x6D25BC, 0x0D254F, 0x0D5244, 0x5DAA38, 0x0B5A4C, /* 2031-2040 */
    0x056D41, 0x24ADB6, 0x049B4A, 0x7A4BBE, 0x0A4B51, 0x0AA546, 0x5B52BA, 0x06D24E, 0x0ADA42, 0x355B37, /* 2041-2050 */
    0x09374B, 0x8497C1, 0x049753, 0x064B48, 0x66A53C, 0x0EA54F, 0x06B244, 0x4AB638, 0x0AAE4C, 0x092E42, /* 2051-2060 */
    0x3C9735, 0x0C9649, 0x7D4ABD, 0x0D4A51, 0x0DA545, 0x55AABA, 0x056A4E, 0x0A6D43, 0x452EB7, 0x052D4B, /* 2061-2070 */
    0x8A95BF, 0x0A9553, 0x0B4A47, 0x6B553B, 0x0AD54F, 0x055A45, 0x4A5D38, 0x0A5B4C, 0x052B42, 0x3A93B6, /* 2071-2080 */
    0x069349, 0x7729BD, 0x06AA51, 0x0AD546, 0x54DABA, 0x04B64E, 0x0A5743, 0x452738, 0x0D264A, 0x8E933E, /* 2081-2090 */
    0x0D5252, 0x0DAA47, 0x66B53B, 0x056D4F, 0x04AE45, 0x4A4EB9, 0x0A4D4C, 0x0D1541, 0x2D92B5          /* 2091-2099 */
};

static const char *const k_ganzhi_60[60] = {
    "甲子", "乙丑", "丙寅", "丁卯", "戊辰", "己巳", "庚午", "辛未", "壬申", "癸酉",
    "甲戌", "乙亥", "丙子", "丁丑", "戊寅", "己卯", "庚辰", "辛巳", "壬午", "癸未",
    "甲申", "乙酉", "丙戌", "丁亥", "戊子", "己丑", "庚寅", "辛卯", "壬辰", "癸巳",
    "甲午", "乙未", "丙申", "丁酉", "戊戌", "己亥", "庚子", "辛丑", "壬寅", "癸卯",
    "甲辰", "乙巳", "丙午", "丁未", "戊申", "己酉", "庚戌", "辛亥", "壬子", "癸丑",
    "甲寅", "乙卯", "丙辰", "丁巳", "戊午", "己未", "庚申", "辛酉", "壬戌", "癸亥",
};

static const char *const k_zodiac[12] = {
    "鼠", "牛", "虎", "兔", "龙", "蛇", "马", "羊", "猴", "鸡", "狗", "猪",
};

static const char *const k_month_name[12] = {
    "正月", "二月", "三月", "四月", "五月", "六月",
    "七月", "八月", "九月", "十月", "十一月", "腊月",
};

static const char *const k_month_cell[12] = {
    "正月", "二月", "三月", "四月", "五月", "六月",
    "七月", "八月", "九月", "十月", "冬月", "腊月",
};

static const char *const k_leap_month_name[12] = {
    "闰正月", "闰二月", "闰三月", "闰四月", "闰五月", "闰六月",
    "闰七月", "闰八月", "闰九月", "闰十月", "闰十一月", "闰腊月",
};

static const char *const k_leap_month_cell[12] = {
    "闰正", "闰二", "闰三", "闰四", "闰五", "闰六",
    "闰七", "闰八", "闰九", "闰十", "闰冬", "闰腊",
};

static const char *const k_day_name[30] = {
    "初一", "初二", "初三", "初四", "初五", "初六", "初七", "初八", "初九", "初十",
    "十一", "十二", "十三", "十四", "十五", "十六", "十七", "十八", "十九", "二十",
    "廿一", "廿二", "廿三", "廿四", "廿五", "廿六", "廿七", "廿八", "廿九", "三十",
};

typedef struct {
    uint8_t     month;
    uint8_t     day;
    const char *name;
    const char *short_name;
} festival_t;

/* 闰月不算这些节日（闰五月初五不是端午），judge 里已经排除 */
static const festival_t k_lunar_festival[] = {
    { 1,  1,  "春节",   "春节" },
    { 1,  15, "元宵节", "元宵" },
    { 5,  5,  "端午节", "端午" },
    { 8,  15, "中秋节", "中秋" },
    { 9,  9,  "重阳节", "重阳" },
    { 12, 8,  "腊八节", "腊八" },
};

static const festival_t k_solar_festival[] = {
    { 1,  1,  "元旦",   "元旦" },
    { 5,  1,  "劳动节", "劳动" },
    { 10, 1,  "国庆节", "国庆" },
};

/* 二十四节气（按公历 1 月小寒起序，每月固定 2 个） */
static const char *const k_solar_term_name[24] = {
    "小寒", "大寒", "立春", "雨水", "惊蛰", "春分",
    "清明", "谷雨", "立夏", "小满", "芒种", "夏至",
    "小暑", "大暑", "立秋", "处暑", "白露", "秋分",
    "寒露", "霜降", "立冬", "小雪", "大雪", "冬至",
};

/* ==========================================================================
 * 二十四节气天文算法（Jean Meeus Ch.25 太阳视黄经，1901..2099 精度 < 1 分钟）
 * ========================================================================== */
static double sun_apparent_lon_deg(double jde)
{
    const double t = (jde - 2451545.0) / 36525.0;
    double l0 = fmod(280.46646 + 36000.76983 * t + 0.0003032 * t * t, 360.0);
    if (l0 < 0.0) {
        l0 += 360.0;
    }
    const double m_deg = fmod(357.52911 + 35999.05029 * t - 0.0001537 * t * t, 360.0);
    const double m = m_deg * (3.14159265358979323846 / 180.0);
    const double c = (1.914602 - 0.004817 * t - 0.000014 * t * t) * sin(m)
                     + (0.019993 - 0.000101 * t) * sin(2.0 * m)
                     + 0.000289 * sin(3.0 * m);
    const double omega = (125.04 - 1934.136 * t) * (3.14159265358979323846 / 180.0);
    double lon = fmod(l0 + c - 0.00569 - 0.00478 * sin(omega), 360.0);
    if (lon < 0.0) {
        lon += 360.0;
    }
    return lon;
}

static double jd_from_ymd(int y, int m, int d)
{
    if (m <= 2) {
        y -= 1;
        m += 12;
    }
    const int a = y / 100;
    const int b = 2 - a + a / 4;
    return floor(365.25 * (y + 4716)) + floor(30.6001 * (m + 1)) + d + b - 1524.5;
}

static void ymd_from_jd(double jd, int *oy, int *om, int *od)
{
    const int z = (int)floor(jd + 0.5);
    const int alpha = (int)floor((z - 1867216.25) / 36524.25);
    const int a = z + 1 + alpha - alpha / 4;
    const int b = a + 1524;
    const int c = (int)floor((b - 122.1) / 365.25);
    const int d = (int)floor(365.25 * c);
    const int e = (int)floor((b - d) / 30.6001);
    *od = b - d - (int)floor(30.6001 * e);
    *om = (e < 14) ? (e - 1) : (e - 13);
    *oy = (*om > 2) ? (c - 4716) : (c - 4715);
}

static uint8_t calc_solar_term_day(int year, int idx)
{
    const double target = (double)((285 + idx * 15) % 360);
    const int m_guess = idx / 2 + 1;
    const int d_guess = (idx % 2 == 0) ? 6 : 21;
    double jd = jd_from_ymd(year, m_guess, d_guess);
    for (int it = 0; it < 5; it++) {
        const double lon = sun_apparent_lon_deg(jd);
        double diff = fmod(target - lon + 540.0, 360.0) - 180.0;
        jd += diff * (365.2422 / 360.0);
    }
    /* JDE -> UTC (Delta T ~ 69s) -> 北京时间 UTC+8 */
    int oy = 0, om = 0, od = 0;
    ymd_from_jd(jd - 69.0 / 86400.0 + 8.0 / 24.0, &oy, &om, &od);
    return (uint8_t)od;
}

static const char *solar_term_of(int gy, int gm, int gd)
{
    static int s_cached_year = 0;
    static uint8_t s_cached_days[24];

    if (gy < LUNAR_FIRST_YEAR || gy > LUNAR_LAST_YEAR || gm < 1 || gm > 12) {
        return NULL;
    }
    if (s_cached_year != gy) {
        for (int i = 0; i < 24; i++) {
            s_cached_days[i] = calc_solar_term_day(gy, i);
        }
        s_cached_year = gy;
    }
    const int base = (gm - 1) * 2;
    if (gd == (int)s_cached_days[base]) {
        return k_solar_term_name[base];
    }
    if (gd == (int)s_cached_days[base + 1]) {
        return k_solar_term_name[base + 1];
    }
    return NULL;
}

/* ==========================================================================
 * 表项解码
 * ========================================================================== */

/** 闰月月份，0 = 无闰月。 */
static int leap_month_of(uint32_t t)
{
    return (int)((t >> 20) & 0x0F);
}

/** 第 idx 个月（0 基，含闰月）的天数：1 = 30 天，0 = 29 天。 */
static int month_len_of(uint32_t t, int idx)
{
    if (idx < 0 || idx > 12) {
        return 29;
    }
    return (t & (0x80000u >> idx)) ? 30 : 29;
}

static bool table_year_ok(int y)
{
    return y >= LUNAR_FIRST_YEAR && y <= LUNAR_LAST_YEAR;
}

int lunar_month_days(int lunar_year, int month, bool leap)
{
    if (!table_year_ok(lunar_year) || month < 1 || month > 12) {
        return 0;
    }
    const uint32_t t = k_lunar_table[lunar_year - LUNAR_FIRST_YEAR];
    const int leap_month = leap_month_of(t);
    if (leap && leap_month != month) {
        return 0;
    }

    /* 该月在所有月（含闰月）里的序号：闰月插在 leap_month 之后 */
    int idx = month - 1;
    if (leap_month != 0 && (month > leap_month || (month == leap_month && leap))) {
        idx++;
    }
    return month_len_of(t, idx);
}

/* ==========================================================================
 * 公历 → 农历
 * ========================================================================== */
static int solar_month_days(int y, int m)
{
    static const uint8_t dim[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (m < 1 || m > 12) {
        return 0;
    }
    if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || (y % 400 == 0))) {
        return 29;
    }
    return dim[m - 1];
}

static bool solar_to_lunar(int gy, int gm, int gd,
                           int *out_y, int *out_m, int *out_d, bool *out_leap)
{
    static const uint16_t month_total[13] = {
        0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334, 365,
    };

    if (!table_year_ok(gy) || gm < 1 || gm > 12 || gd < 1 || gd > solar_month_days(gy, gm)) {
        return false;
    }

    const uint32_t t = k_lunar_table[gy - LUNAR_FIRST_YEAR];

    /* 当年春节距 1 月 1 日多少天 */
    int spring = (int)(t & 0x1F) - 1;
    if (((t & 0x60) >> 5) != 1) {
        spring += 31;
    }

    int by_greg = (int)month_total[gm - 1] + gd - 1;
    if ((gy % 4) == 0 && gm > 2) {
        by_greg++;       /* 1901..2099 内"能被 4 整除即闰年"成立 */
    }

    if (by_greg >= spring) {
        /* 春节及以后：从正月初一往后数 */
        int rest = by_greg - spring;
        int month = 1;
        int index = 1;
        bool leap = false;
        int len = month_len_of(t, index - 1);

        while (rest >= len) {
            rest -= len;
            index++;
            if (month == leap_month_of(t)) {
                leap = !leap;
                if (!leap) {
                    month++;
                }
            } else {
                month++;
            }
            len = month_len_of(t, index - 1);
        }
        *out_y = gy;
        *out_m = month;
        *out_d = rest + 1;
        *out_leap = leap;
        return true;
    }

    /* 春节以前：算上一年的腊月 */
    int back = spring - by_greg;
    int year = gy - 1;
    if (!table_year_ok(year)) {
        return false;
    }
    const uint32_t pt = k_lunar_table[year - LUNAR_FIRST_YEAR];
    int month = 12;
    int index = (leap_month_of(pt) == 0) ? 12 : 13;
    bool leap = false;
    int len = month_len_of(pt, index - 1);

    while (back > len) {
        back -= len;
        index--;
        if (!leap) {
            month--;
        }
        if (month == leap_month_of(pt)) {
            leap = !leap;
        }
        len = month_len_of(pt, index - 1);
    }

    *out_y = year;
    *out_m = month;
    *out_d = len - back + 1;
    *out_leap = leap;
    return true;
}

/* ==========================================================================
 * 节日
 * ========================================================================== */
static const char *lunar_festival_of(int ly, int lm, int ld, bool leap, const char **out_short)
{
    if (leap) {
        return NULL;             /* 闰月不过节 */
    }
    for (size_t i = 0; i < sizeof(k_lunar_festival) / sizeof(k_lunar_festival[0]); i++) {
        if (k_lunar_festival[i].month == lm && k_lunar_festival[i].day == ld) {
            if (out_short != NULL) {
                *out_short = k_lunar_festival[i].short_name;
            }
            return k_lunar_festival[i].name;
        }
    }
    /* 除夕：腊月的最后一天（29/30 两种年份都要命中） */
    if (lm == 12 && ld == lunar_month_days(ly, 12, false)) {
        if (out_short != NULL) {
            *out_short = "除夕";
        }
        return "除夕";
    }
    return NULL;
}

static const char *solar_festival_of(int gm, int gd, const char **out_short)
{
    for (size_t i = 0; i < sizeof(k_solar_festival) / sizeof(k_solar_festival[0]); i++) {
        if (k_solar_festival[i].month == gm && k_solar_festival[i].day == gd) {
            if (out_short != NULL) {
                *out_short = k_solar_festival[i].short_name;
            }
            return k_solar_festival[i].name;
        }
    }
    return NULL;
}

/* ==========================================================================
 * 对外接口
 * ========================================================================== */
bool lunar_from_solar(int year, int month, int day, lunar_date_t *out)
{
    if (out == NULL) {
        return false;
    }
    memset(out, 0, sizeof(*out));

    int ly = 0, lm = 0, ld = 0;
    bool leap = false;
    if (!solar_to_lunar(year, month, day, &ly, &lm, &ld, &leap)) {
        return false;
    }

    const int gz_idx = ((ly - 4) % 60 + 60) % 60;
    out->valid = true;
    out->year = (int16_t)ly;
    out->month = (uint8_t)lm;
    out->day = (uint8_t)ld;
    out->leap = leap;
    out->year_ganzhi = k_ganzhi_60[gz_idx];
    out->zodiac = k_zodiac[gz_idx % 12];
    out->month_name = leap ? k_leap_month_name[lm - 1] : k_month_name[lm - 1];
    out->day_name = k_day_name[ld - 1];

    const char *f_short = NULL;
    const char *f = lunar_festival_of(ly, lm, ld, leap, &f_short);
    if (f == NULL) {
        f = solar_festival_of(month, day, &f_short);
    }
    out->festival = f;
    out->solar_term = solar_term_of(year, month, day);
    if (f_short != NULL) {
        out->cell_text = f_short;
    } else if (out->solar_term != NULL) {
        out->cell_text = out->solar_term;
    } else if (ld == 1) {
        out->cell_text = leap ? k_leap_month_cell[lm - 1] : k_month_cell[lm - 1];
    } else {
        out->cell_text = out->day_name;
    }
    return true;
}

/** 公历日期加 n 天（n 可为 0），只处理 1..12 月和 28..31 天。 */
static void date_add_days(int *y, int *m, int *d, int n)
{
    if (*m < 1 || *m > 12 || *d < 1) {
        return;
    }
    *d += n;
    for (;;) {
        const int len = solar_month_days(*y, *m);
        if (len <= 0 || *d <= len) {
            break;
        }
        *d -= len;
        if (++(*m) > 12) {
            *m = 1;
            (*y)++;
        }
        if (*y > LUNAR_LAST_YEAR) {
            break;
        }
    }
}

int lunar_find_festival(int year, int month, int day, int max_days,
                        char *name, size_t name_len)
{
    if (!table_year_ok(year) || month < 1 || month > 12 ||
        day < 1 || day > solar_month_days(year, month)) {
        return -1;
    }
    if (max_days < 0 || max_days > 60) {
        max_days = 60;
    }
    for (int i = 0; i <= max_days; i++) {
        int y = year, m = month, d = day;
        date_add_days(&y, &m, &d, i);

        lunar_date_t ld;
        if (!lunar_from_solar(y, m, d, &ld)) {
            continue;
        }
        const char *ev = (ld.festival != NULL) ? ld.festival : ld.solar_term;
        if (ev == NULL) {
            continue;
        }
        if (name != NULL && name_len > 0) {
            (void)strlcpy(name, ev, name_len);
        }
        return i;
    }
    return -1;
}
