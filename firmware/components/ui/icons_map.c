/**
 * @file icons_map.c
 * @brief 和风图标代码归类实现。
 */

#include "icons_map.h"

#include <stdlib.h>
#include <string.h>

#include "icons.h"

/* 和风图标代码归类表。
 * 键是百位/十位组合，实际代码是三位字符串，这里按 "类别段" 匹配。 */
typedef struct {
    const char *prefix;      /* 代码前缀，NULL 表示兜底 */
    const lv_image_dsc_t *icon_day;
    const lv_image_dsc_t *icon_night;
    bool precip;
} icon_rule_t;

static const icon_rule_t RULES[] = {
    { "100", &w_sun,      &w_moon,  false },  /* 晴 */
    { "150", &w_moon,     &w_moon,  false },  /* 晴（夜） */
    { "101", &w_cloudy,   &w_moon,  false },  /* 多云 */
    { "102", &w_cloudy,   &w_moon,  false },  /* 少云 */
    { "103", &w_cloudy,   &w_cloudy, false }, /* 晴间多云 */
    { "104", &w_overcast, &w_overcast, false },/* 阴 */
    { "151", &w_moon,     &w_moon,  false },
    { "152", &w_moon,     &w_moon,  false },
    { "153", &w_cloudy,   &w_cloudy, false },
    { "300", &w_rain,     &w_rain,  true  },  /* 阵雨 */
    { "301", &w_rain,     &w_rain,  true  },  /* 强阵雨 */
    { "302", &w_storm,    &w_storm, true  },  /* 雷阵雨 */
    { "303", &w_storm,    &w_storm, true  },  /* 强雷阵雨 */
    { "304", &w_storm,    &w_storm, true  },  /* 雷阵雨伴冰雹 */
    { "305", &w_rain,     &w_rain,  true  },  /* 小雨 */
    { "306", &w_rain,     &w_rain,  true  },  /* 中雨 */
    { "307", &w_rain,     &w_rain,  true  },  /* 大雨 */
    { "308", &w_rain,     &w_rain,  true  },  /* 极端降雨 */
    { "309", &w_rain,     &w_rain,  true  },  /* 毛毛雨 */
    { "310", &w_rain,     &w_rain,  true  },  /* 暴雨 */
    { "311", &w_rain,     &w_rain,  true  },  /* 大暴雨 */
    { "312", &w_rain,     &w_rain,  true  },  /* 特大暴雨 */
    { "313", &w_rain,     &w_rain,  true  },  /* 冻雨 */
    { "314", &w_rain,     &w_rain,  true  },
    { "315", &w_rain,     &w_rain,  true  },
    { "316", &w_rain,     &w_rain,  true  },
    { "317", &w_rain,     &w_rain,  true  },
    { "318", &w_rain,     &w_rain,  true  },
    { "350", &w_rain,     &w_rain,  true  },
    { "351", &w_rain,     &w_rain,  true  },
    { "399", &w_rain,     &w_rain,  true  },
    { "400", &w_snow,     &w_snow,  true  },  /* 小雪 */
    { "401", &w_snow,     &w_snow,  true  },  /* 中雪 */
    { "402", &w_snow,     &w_snow,  true  },  /* 大雪 */
    { "403", &w_snow,     &w_snow,  true  },  /* 暴雪 */
    { "404", &w_snow,     &w_snow,  true  },  /* 雨夹雪 */
    { "405", &w_snow,     &w_snow,  true  },
    { "406", &w_snow,     &w_snow,  true  },
    { "407", &w_snow,     &w_snow,  true  },  /* 阵雪 */
    { "408", &w_snow,     &w_snow,  true  },
    { "409", &w_snow,     &w_snow,  true  },
    { "410", &w_snow,     &w_snow,  true  },
    { "456", &w_snow,     &w_snow,  true  },
    { "457", &w_snow,     &w_snow,  true  },
    { "499", &w_snow,     &w_snow,  true  },
    { "500", &w_fog,      &w_fog,   false },  /* 薄雾 */
    { "501", &w_fog,      &w_fog,   false },  /* 雾 */
    { "502", &w_fog,      &w_fog,   false },  /* 霾 */
    { "503", &w_dust,     &w_dust,  false },  /* 扬沙 */
    { "504", &w_dust,     &w_dust,  false },  /* 浮尘 */
    { "507", &w_dust,     &w_dust,  false },  /* 沙尘暴 */
    { "508", &w_dust,     &w_dust,  false },  /* 强沙尘暴 */
    { "509", &w_fog,      &w_fog,   false },  /* 浓雾 */
    { "510", &w_fog,      &w_fog,   false },
    { "511", &w_fog,      &w_fog,   false },
    { "512", &w_fog,      &w_fog,   false },
    { "513", &w_fog,      &w_fog,   false },
    { "514", &w_fog,      &w_fog,   false },
    { "515", &w_fog,      &w_fog,   false },
    { "900", &w_sun,      &w_moon,  false },  /* 热 */
    { "901", &w_snow,     &w_snow,  false },  /* 冷 */
    { "999", &w_star,     &w_star,  false },  /* 未知 */
};

#define RULE_COUNT (sizeof(RULES) / sizeof(RULES[0]))

const lv_image_dsc_t *icon_map_weather(const char *code, bool is_night)
{
    if (code == NULL || code[0] == '\0') {
        return &w_star;
    }

    /* 完整三位匹配优先 */
    for (size_t i = 0; i < RULE_COUNT; i++) {
        if (strncmp(code, RULES[i].prefix, 3) == 0) {
            return is_night ? RULES[i].icon_night : RULES[i].icon_day;
        }
    }

    /* 退一步：按百位归类（例如 3xx 一律当雨） */
    switch (code[0]) {
    case '1':
        return is_night ? &w_moon : &w_sun;
    case '2':
        return &w_moon;
    case '3':
        return &w_rain;
    case '4':
        return &w_snow;
    case '5':
        return &w_fog;
    default:
        return &w_star;
    }
}

bool icon_map_is_precip(const char *code)
{
    if (code == NULL) {
        return false;
    }
    for (size_t i = 0; i < RULE_COUNT; i++) {
        if (strncmp(code, RULES[i].prefix, 3) == 0) {
            return RULES[i].precip;
        }
    }
    return (code[0] == '3' || code[0] == '4');
}
