/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "voice_lang.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "voice_text.h"
#include "sdkconfig.h"
#if CONFIG_VOICE_LOCAL_VOICE
#include "voice_settings.h"
#endif
#if !CONFIG_VOICE_UI_FREEINK
#include "lvgl.h"
#if CONFIG_VOICE_CJK_FONT_NOTO
LV_FONT_DECLARE(voice_font_cjk_noto_16)
#define LABEL_CJK_FONT voice_font_cjk_noto_16
#elif CONFIG_VOICE_CJK_FONT
LV_FONT_DECLARE(voice_font_cjk_16)
#define LABEL_CJK_FONT voice_font_cjk_16
#endif
#endif

/*
 * A translation is looked up by its English text, so a caption the code
 * changes falls back to English rather than to the wrong words.
 * test_muse_lang.py checks that each English text is still in the code, that
 * a translation keeps its format conversions and status names their upper
 * case, and that every letter is one its fonts have. A language adds its
 * tables, the Montserrat sizes its letters need and a Kconfig choice. The
 * touch boards' settings pages (voice_settings_ui.c) go through voice_lang_menu.
 */
typedef struct {
    const char *en, *text;
} voice_lang_entry_t;

#if CONFIG_VOICE_LOCAL_VOICE || CONFIG_VOICE_UI_LANG_VI || CONFIG_VOICE_UI_LANG_PT_BR
static const char *lookup(const voice_lang_entry_t *t, size_t n, const char *en)
{
    for (size_t i = 0; i < n; i++) {
        if (!strcmp(t[i].en, en)) {
            return t[i].text;
        }
    }
    return en;
}
#endif

#if CONFIG_VOICE_LOCAL_VOICE
static const voice_lang_entry_t VOICE_STATUS_ZH[] = {
    { "WAKING UP", "正在启动" },
    { "READY", "就绪" },
    { "CONNECT TO PC", "请连接电脑" },
    { "LISTENING", "等待说话" },
    { "RECORDING", "正在录音" },
    { "PROCESSING", "正在处理" },
    { "Voice history", "转写历史" },
    { "New transcript", "新转写" },
    { "Older", "较早" },
    { "Newer", "较新" },
    { "Assistant reply", "对话回复" },
    { "Conversation incomplete", "对话未完成" },
    { "No transcript yet", "还没有转写" },
    { "Written to PC", "已写入电脑" },
    { "Unconfirmed", "写入未确认" },
    { "Write unconfirmed", "写入未确认" },
    { "Not written", "未写入" },
    { "App", "应用" },
    { "Target app", "目标应用" },
    { "Target unknown", "目标应用未知" },
    { "Notepad", "记事本" },
    { "WeChat", "微信" },
    { "THINKING", "正在转写" },
    { "WORKING", "处理中" },
    { "SPEAKING", "正在朗读" },
    { "ERROR", "出错了" },
    { "GOODBYE", "再见" },
    { "USB POWER", "USB 供电" },
    { "CHARGING %d%%", "充电中 %d%%" },
    { "BATTERY %d%%", "电量 %d%%" },
};

static const voice_lang_entry_t VOICE_MESSAGES_ZH[] = {
    { "CONNECT TO PC", "请连接电脑" },
    { "WAKING UP...", "正在启动..." },
    { "LISTENING...", "正在听..." },
    { "RECORDING...", "正在录音..." },
    { "LISTENING %.1fs", "正在听 %.1f 秒" },
    { "RECORDING %.1fs", "录音 %.1f 秒" },
    { "AUDIO INIT FAILED", "音频初始化失败" },
    { "MICROPHONE ERROR - TRY AGAIN", "麦克风异常，请重试" },
    { "HOLD LONGER TO TALK", "请长按说话" },
    { "SPEAKER ON", "语音朗读已开启" },
    { "SPEAKER OFF", "语音朗读已关闭" },
    { "HOLD TO MUTE", "长按关闭朗读" },
    { "HOLD TO UNMUTE", "长按开启朗读" },
    { "HOLD TO POWER OFF", "长按关机" },
    { "GOODBYE!", "再见" },
    { "COULDN'T POWER OFF", "关机失败" },
    { "RESTARTING...", "正在重启..." },
};

static const voice_lang_entry_t VOICE_MENU_ZH[] = {
    { "Voice", "语音转写" },
    { "SETTINGS", "设置" },
    { "Language", "语言" },
    { "LANGUAGE", "语言" },
    { "Could not save language", "无法保存语言设置" },
    { "Show recent transcript", "显示转写历史" },
    { "Bluetooth", "蓝牙" },
    { "BLUETOOTH", "蓝牙" },
    { "Pairing", "正在配对" },
    { "Computer connected", "电脑已连接" },
    { "Waiting for computer", "等待电脑连接" },
    { "Not paired", "未配对" },
    { "Pair computer", "配对电脑" },
    { "Replace computer", "更换配对电脑" },
    { "Tap to replace computer", "再次点击确认更换" },
    { "Replacing the computer deletes its pairing and watch history, then restarts.", "更换电脑会清除旧配对和手表历史，然后重启。" },
    { "Reconnect", "重新连接" },
    { "Repair pairing", "修复配对" },
    { "Start Voice on your computer before pairing.", "配对前，请在电脑上启动 Voice。" },
    { "Factory reset", "恢复出厂设置" },
    { "Factory reset deletes watch history, Bluetooth pairing, saved Wi-Fi and settings, then restarts.",
      "恢复出厂设置会清除手表历史、蓝牙配对、已保存的 Wi-Fi 和设置，然后重启。" },
    { "Confirm factory reset", "再次点击确认恢复" },
    { "Clearing data...", "正在清除数据" },
    { "Cleanup failed. Retry below.", "清除失败，请在下方重试。" },
    { "Finish the firmware update before clearing data.", "请先完成固件更新，再清除数据。" },
    { "Retry replacement", "重试更换电脑" },
    { "Retry factory reset", "重试恢复出厂设置" },
    { "Could not start. Try again.", "操作未能启动，请重试。" },
    { "Confirm pairing on your computer", "请在电脑上确认配对" },
    { "VOICE", "语音转写" },
    { "Automatic dictation", "自动转写" },
    { "Background listening", "后台运行" },
    { "Voice detection (VAD)", "VAD 人声检测" },
    { "Local conversation", "本地语音会话" },
    { "Local model unavailable on PC", "电脑端本地模型未就绪" },
    { "Online conversation", "在线语音会话" },
    { "DeepSeek receives your conversation transcripts.", "语音会话的转写内容将发送到 DeepSeek。" },
    { "New conversation", "新建会话" },
    { "Thinking", "正在思考" },
    { "Read aloud", "语音朗读" },
    { "Read aloud off", "朗读已关闭" },
    { "Ready", "就绪" },
    { "Connect to Voice on PC", "请连接电脑 Voice" },
    { "Recording", "正在录音" },
    { "Transcribing", "正在转写" },
    { "Reading aloud", "正在朗读" },
    { "Listening", "正在听" },
    { "Waiting for Voice", "等待 Voice 就绪" },
    { "Offline", "未连接" },
    { "About", "关于" },
    { "ABOUT", "关于" },
    { "Firmware version", "固件版本" },
    { "Wi-Fi IP address", "Wi-Fi IP 地址" },
    { "WI-FI", "Wi-Fi" },
    { "Off", "已关闭" },
    { "On", "已开启" },
    { "Not set", "未设置" },
    { "Joining", "正在连接" },
    { "Joining...", "正在连接..." },
    { "Failed", "连接失败" },
    { "Not nearby", "附近无已存网络" },
    { "Wi-Fi is off", "Wi-Fi 已关闭" },
    { "No saved networks. Scan and pick one.", "没有已存网络，请搜索并选择一个。" },
    { "Joining %s\n%s", "正在连接 %s\n%s" },
    { "Connected to %s\n%s", "已连接 %s\n%s" },
    { "Connected to %s\n%s  -  %d dBm", "已连接 %s\n%s  -  %d dBm" },
    { "Couldn't join %s\n%s", "无法连接 %s\n%s" },
    { "Can't join; retrying", "连接失败，正在重试" },
    { "New network not found", "未找到新网络" },
    { "Incompatible Wi-Fi security", "Wi-Fi 安全设置不兼容" },
    { "Check Wi-Fi password and security", "请检查 Wi-Fi 密码和安全设置" },
    { "New network did not assign an IP address", "新网络未分配 IP 地址" },
    { "Wi-Fi join timed out", "连接 Wi-Fi 超时" },
    { "Could not save Wi-Fi settings", "无法保存 Wi-Fi 设置" },
    { "Wi-Fi settings unchanged", "Wi-Fi 设置未更改" },
    { "No saved network nearby", "附近没有已存网络" },
    { "No saved network nearby\nLooking again within a minute", "附近没有已存网络\n将在一分钟内重试" },
    { "Saved networks", "已存网络" },
    { "Tap to forget", "再次点击忘记网络" },
    { "Connected", "已连接" },
    { "Hidden", "隐藏网络" },
    { "saved", "已保存" },
    { "secured", "加密" },
    { "open", "开放" },
    { "saved  ", "已保存  " },
    { "open  ", "开放  " },
    { LV_SYMBOL_REFRESH "  Scan for networks", LV_SYMBOL_REFRESH "  搜索网络" },
    { "Scanning...", "正在搜索..." },
    { "No networks found", "未发现网络" },
    { "Other network...", "其他网络..." },
    { "Other network", "其他网络" },
    { "Network name", "网络名称" },
    { "Password", "密码" },
    { "Empty if it's open", "无密码时留空" },
    { "MAC address", "MAC 地址" },
    { "Remembers up to 8 networks and joins the strongest one in range. Tap a saved one twice to forget it.",
      "最多保存 8 个网络，自动连接信号最强的已存网络。连续点击两次可忘记网络。" },
    { "Show", "显示" },
    { "Hide", "隐藏" },
    { "space", "空格" },
    { "PROXY", "代理" },
    { "Configure Proxy", "配置代理" },
    { "Proxy server", "代理服务器" },
    { "Proxy port", "代理端口" },
    { "Proxy username", "代理用户名" },
    { "Proxy password", "代理密码" },
    { "Host name or IP", "主机名或 IP" },
    { "Optional", "选填" },
    { "Server", "服务器" },
    { "Port", "端口" },
    { "Username", "用户名" },
    { "Save", "保存" },
    { "Saved", "已保存" },
    { "Saving...", "正在保存..." },
    { "Save failed; try again", "保存失败，请重试" },
    { "Check server, port and authentication", "请检查服务器、端口和身份验证" },
    { "Busy or network forgotten; try again", "网络忙或已删除，请重试" },
    { "Invalid; select mode", "配置无效，请选择模式" },
    { "Manual: HTTP CONNECT", "手动：HTTP CONNECT" },
    { "Manual: SOCKS5", "手动：SOCKS5" },
    { "Cloud connections use this network's proxy. Local traffic stays direct.", "云端连接走代理，本地流量直连。" },
    { "Appearance", "外观" },
    { "APPEARANCE", "外观" },
    { "Theme", "主题" },
    { "Automatic", "自动" },
    { "Dark", "深色" },
    { "Light", "浅色" },
    { "Automatic follows the content background when available.", "自动根据内容背景切换主题。" },
    { "Could not save appearance", "无法保存外观设置" },
    { "Avatar", "表情" },
    { "AVATAR", "表情" },
    { "Source", "来源" },
    { "Status", "状态" },
    { "Personal", "自定义" },
    { "Built-in", "内置" },
    { "Refresh now", "立即刷新" },
    { "Clear saved avatar", "清除已存表情" },
    { "Run apps", "运行应用" },
    { "Apps", "应用" },
#if CONFIG_VOICE_VIDEO
    { "Phone camera", "手机相机" },
    { "Starting video", "正在连接画面" },
    { "Waiting for phone video", "等待手机发送画面" },
    { "Open a camera sender on this Wi-Fi", "请在同一 Wi-Fi 下打开摄像头发送端" },
    { "No phone", "未连接手机" },
#endif
    { "Screen", "屏幕" },
    { "SCREEN", "屏幕" },
    { "Sound", "声音" },
    { "SOUND", "声音" },
    { "Volume", "音量" },
    { "Vol %d%%", "音量 %d%%" },
    { "Speaker", "扬声器" },
    { "Mic gain", "麦克风增益" },
    { "Wake word", "唤醒词" },
    { "Say \"Hey, Jarvis!\" on the watch face with voice detection enabled.", "开启人声检测后，在表盘说「Hey, Jarvis!」。" },
    { "Say \"Hey, Jarvis!\" to start a voice note hands-free.", "说「Hey, Jarvis!」开始录音。" },
    { "Mic level", "麦克风电平" },
    { "Mic only", "仅麦克风" },
    { "No audio", "无音频设备" },
    { "Talk at arm's length: the bar should reach green (-30 to -15 dBFS) without going orange.",
      "在一臂距离说话，电平应达到绿色（-30 至 -15 dBFS），避免进入橙色区间。" },
    { "Brightness", "亮度" },
    { "Text size", "文字大小" },
    { "Extra small", "特小" },
    { "Small", "小" },
    { "Medium", "中" },
    { "Large", "大" },
    { "Extra large", "特大" },
    { "Sleep", "休眠" },
    { "AUTO-SLEEP", "自动休眠" },
    { "Never", "永不" },
    { "30 seconds", "30 秒" },
    { "1 minute", "1 分钟" },
    { "2 minutes", "2 分钟" },
    { "5 minutes", "5 分钟" },
    { "10 minutes", "10 分钟" },
    { "Custom", "自定义" },
    { "Turn the screen off after this much idle time:", "闲置多久后关闭屏幕？" },
    { LV_SYMBOL_EYE_CLOSE "  Sleep now", LV_SYMBOL_EYE_CLOSE "  立即休眠" },
    { "Tap the screen or press either button to wake.", "轻点屏幕或按下任一按键即可唤醒。" },
    { "Lift to wake", "抬腕唤醒" },
    { "Face-down quiet", "屏幕朝下时静音" },
    { "Lift to wake: lift and tilt the screen toward you. "
      "Face-down quiet silences playback until you turn it back. "
      "Motion controls use extra battery and cannot wake a powered-off device.",
      "抬腕并将屏幕转向自己即可唤醒。屏幕朝下时暂停声音。动作感应会增加耗电，关机后无法唤醒。" },
    { "Battery", "电池" },
    { "BATTERY", "电池" },
    { "Used", "已耗电量" },
    { "A full charge", "满电续航" },
    { "Screen off", "熄屏" },
    { "Chip asleep", "芯片休眠" },
    { "Wakes", "唤醒次数" },
    { "CPU busy", "CPU 活跃时间" },
    { LV_SYMBOL_REFRESH "  Start over", LV_SYMBOL_REFRESH "  重新测量" },
    { "Measures from unplugging USB until it's plugged back in. The gauge moves in 1% steps, so give it a few hours. Chip asleep is time in light sleep; CPU busy is time a core was running a task.",
      "从拔出 USB 测量至再次接入。电量按 1% 更新。芯片休眠指浅睡眠时间，CPU 活跃指运行任务的时间。" },
    { "%d h %d min", "%d 小时 %d 分" },
    { "%d min", "%d 分钟" },
    { "No battery", "未检测到电池" },
    { "Unplug USB to start measuring.", "拔出 USB 后开始测量。" },
    { "On battery for %s", "电池供电 %s" },
    { "Last run: %s on battery", "上次电池供电 %s" },
    { "None", "无" },
    { "%d%%, %d.%d%%/h", "%d%%，每小时 %d.%d%%" },
    { "lasts ~%d h", "约 %d 小时" },
    { "%d%% so far", "目前 %d%%" },
    { "measuring", "测量中" },
    { "Also kept awake by: %s", "唤醒原因：%s" },
    { "Power off", "关机" },
    { "POWER", "电源" },
    { "Power the device off completely?", "关闭手表电源？" },
    { LV_SYMBOL_POWER "  Power off", LV_SYMBOL_POWER "  关机" },
    { LV_SYMBOL_REFRESH "  Restart", LV_SYMBOL_REFRESH "  重启" },
    { "Cancel", "取消" },
    { "screen", "屏幕" },
    { "Tap the screen to turn it back on.", "轻点屏幕即可重新开机。" },
    { "Press the %s button to turn it back on. To just turn the screen off, press the %s button.",
      "按 %s 键重新开机。要熄屏，请按 %s 键。" },
    { "Press the %s button to turn it back on.", "按 %s 键重新开机。" },
};

#define VOICE_TRANSLATE(table, text) (voice_settings_language() == VOICE_LANGUAGE_CHINESE \
    ? lookup(table, sizeof(table) / sizeof(table[0]), text) : (text))

const char *voice_lang_status(const char *en)
{
    return VOICE_TRANSLATE(VOICE_STATUS_ZH, en);
}

const char *voice_lang_message(const char *en)
{
    return VOICE_TRANSLATE(VOICE_MESSAGES_ZH, en);
}

const char *voice_lang_menu(const char *en)
{
    return VOICE_TRANSLATE(VOICE_MENU_ZH, en);
}

const lv_font_t *voice_lang_montserrat(const lv_font_t *font)
{
#if CONFIG_VOICE_CJK_FONT
    static const lv_font_t *const base[] = {
        &lv_font_montserrat_14, &lv_font_montserrat_16,
        &lv_font_montserrat_20, &lv_font_montserrat_28,
    };
    static lv_font_t copies[sizeof(base) / sizeof(base[0])];
    for (size_t i = 0; i < sizeof(base) / sizeof(base[0]); i++) {
        if (font != base[i]) continue;
        if (!copies[i].get_glyph_dsc) {
            copies[i] = *font;
            copies[i].fallback = &LABEL_CJK_FONT;
        }
        return &copies[i];
    }
#endif
    return font;
}

#elif CONFIG_VOICE_UI_LANG_VI || CONFIG_VOICE_UI_LANG_PT_BR
#if CONFIG_VOICE_UI_LANG_VI
/* Short names, upper case like the English: they head the screen. */
static const voice_lang_entry_t STATUS[] = {
    { "WAKING UP", "ĐANG KHỞI ĐỘNG" },
    { "READY", "SẴN SÀNG" },
    { "LISTENING", "ĐANG NGHE" },
    { "THINKING", "ĐANG NGHĨ" },
    { "SPEAKING", "ĐANG NÓI" },
    { "ERROR", "LỖI" },
    { "GOODBYE", "TẠM BIỆT" },
    { "WI-FI OFF", "WI-FI ĐANG TẮT" },
    { "SET UP WI-FI", "CHƯA CÀI WI-FI" },
    { "NO WI-FI", "KHÔNG CÓ WI-FI" },
    { "RECONNECTING", "ĐANG KẾT NỐI LẠI" },
    { "CONNECTING", "ĐANG KẾT NỐI" },
    { "USB POWER", "NGUỒN USB" },
    { "CHARGING %d%%", "ĐANG SẠC %d%%" },
    { "BATTERY %d%%", "PIN %d%%" },
};

/* Sentence case: a capital with two marks (Ấ, Ễ) is cramped in 16 px. */
static const voice_lang_entry_t MESSAGES[] = {
    /* The voice path */
    { "WAKING UP...", "Đang khởi động..." },
    { "LISTENING...", "Đang nghe..." },
    { "RECORDING...", "Đang ghi âm..." },
    { "LISTENING %.1fs", "Đang nghe %.1fs" },
    { "RECORDING %.1fs", "Đang ghi âm %.1fs" },
    { "SENDING VOICE NOTE", "Đang gửi tin nhắn thoại" },
    { "NOTE SENT - WAITING FOR MUSE", "Đã gửi, đang chờ Muse" },
    { "HOLD LONGER TO TALK", "Giữ nút lâu hơn để nói" },
    { "RECORD A LONGER NOTE", "Hãy ghi âm lâu hơn" },
    { "MICROPHONE ERROR - TRY AGAIN", "Lỗi mic - thử lại" },
    { "SET UP MUSE FIRST", "Hãy cài đặt Muse trước" },
    { "NO WI-FI", "Không có Wi-Fi" },
    { "AUDIO INIT FAILED", "Lỗi khởi động âm thanh" },
    /* Notes saved to send later */
    { "COULDN'T SAVE THE NOTE", "Không lưu được tin nhắn" },
    { "SAVED, WILL TRY AGAIN", "Đã lưu, sẽ thử lại" },
    { "SAVED, SENDS WHEN ONLINE", "Đã lưu, sẽ gửi khi có mạng" },
    { "SENDING SAVED NOTE", "Đang gửi tin nhắn đã lưu" },
    { "SAVED NOTE SENT", "Đã gửi tin nhắn đã lưu" },
    { "COULDN'T SEND A SAVED NOTE", "Không gửi được tin nhắn đã lưu" },
    { "SAVED NOTE: WILL TRY AGAIN", "Tin nhắn đã lưu: sẽ thử lại" },
    { "NOTES STILL WAITING TO SEND", "Còn tin nhắn chờ gửi" },
    { "MAY HAVE SENT - SEE MUSE APP", "Có thể đã gửi: xem app Muse" },
    /* A turn that failed */
    { "CAN'T REACH MUSE", "Không kết nối được Muse" },
    { "MUSE NOT SET UP", "Chưa cài đặt Muse" },
    { "LOST CONNECTION TO MUSE", "Mất kết nối với Muse" },
    { "NO REPLY FROM MUSE", "Muse chưa trả lời" },
    { "DIDN'T CATCH THAT", "Chưa nghe rõ, nói lại nhé" },
    { "MUSE STOPPED LISTENING", "Muse đã ngừng nghe" },
    { "MUSE COULDN'T LISTEN", "Muse không nghe được" },
    { "MUSE DIDN'T TAKE IT", "Muse không nhận tin nhắn" },
    { "INTERRUPTED", "Đã bị ngắt" },
    { "CANCELLED", "Đã huỷ" },
    { "SETTINGS CHANGED", "Đã đổi cài đặt" },
    { "REPLY TOO LONG", "Câu trả lời quá dài" },
    { "REPLY TOO LONG: SEE MUSE APP", "Trả lời quá dài: xem app Muse" },
    { "REPLY BUFFER LIMIT - TRY AGAIN", "Bộ nhớ đệm đầy, thử lại nhé" },
    { "MUSE REPLY ACCESS DENIED (403)", "Muse từ chối truy cập (403)" },
    { "MUSE REPLY AUTH REQUIRED (401)", "Muse cần đăng nhập lại (401)" },
    { "CAN'T SUBSCRIBE TO MUSE", "Không nhận được tin từ Muse" },
    { "CAN'T KEEP UP", "Xử lý không kịp" },
    { "OUT OF MEMORY", "Hết bộ nhớ" },
    /* Buttons and power */
    { "SPEAKER ON", "Đã bật loa" },
    { "SPEAKER OFF", "Đã tắt loa" },
    { "HOLD TO MUTE", "Giữ để tắt tiếng" },
    { "HOLD TO UNMUTE", "Giữ để bật tiếng" },
    { "HOLD TO POWER OFF", "Giữ để tắt máy" },
    { "GOODBYE!", "Tạm biệt!" },
    { "COULDN'T POWER OFF", "Không tắt được máy" },
    { "PHONE SETUP ON", "Đã bật cài đặt qua điện thoại" },
    { "PHONE SETUP: %s", "Cài qua ĐT: %s" },
    { "PHONE SETUP OFF", "Đã tắt cài đặt qua điện thoại" },
    { "RESETTING...", "Đang đặt lại..." },
    { "RESTARTING...", "Đang khởi động lại..." },
};

/* The button menu (voice_menu.c) and the pairing card (voice_ui.c): sentence
 * case, in Montserrat, but for the titles and pages, drawn in unscii, whose
 * accented letters come from the caption font. */
static const voice_lang_entry_t MENU[] = {
    /* Rows */
    { "Volume", "Âm lượng" },
    { "Speaker", "Loa" },
    { "Brightness", "Độ sáng" },
    { "Mic gain", "Độ nhạy mic" },
    { "Auto-sleep", "Tự ngủ" },
    { "Text size", "Cỡ chữ" },
    { "Phone setup", "Cài qua điện thoại" },
    { "Status", "Trạng thái" },
    { "Battery", "Pin" },
    { "Reset pairing", "Đặt lại ghép nối" },
    { "Screen off", "Tắt màn hình" },
    { "Power off", "Tắt máy" },
    { "Close menu", "Đóng menu" },
    /* What the talk button does */
    { "Change", "Đổi" },
    { "Toggle", "Bật/tắt" },
    { "Open", "Mở" },
    { "Select", "Chọn" },
    { "Close", "Đóng" },
    { "Back", "Quay lại" },
    { "Reset", "Đặt lại" },
    { "Cancel", "Huỷ" },
    { "Esc Back", "Esc Quay lại" },
    { "Esc Cancel", "Esc Huỷ" },
    { LV_SYMBOL_DOWN " Down", LV_SYMBOL_DOWN " Xuống" },
    { "Down " LV_SYMBOL_RIGHT, "Xuống " LV_SYMBOL_RIGHT },
    /* Values */
    { "On", "Bật" },
    { "Off", "Tắt" },
    { "Not set", "Chưa cài" },
    { "Joining", "Đang vào" },
    { "Failed", "Lỗi" },
    { "Not found", "Không thấy" },
    { "Never", "Không bao giờ" },
    { "30 s", "30 giây" },
    { "1 min", "1 phút" },
    { "2 min", "2 phút" },
    { "5 min", "5 phút" },
    { "10 min", "10 phút" },
    { "Small", "Nhỏ" },
    { "Medium", "Vừa" },
    { "Large", "Lớn" },
    { "Extra small", "Rất nhỏ" },
    { "Extra large", "Rất lớn" },
    { "Custom", "Tuỳ chỉnh" },
    /* Titles, upper case */
    { "MENU", "CÀI ĐẶT" },
    { "MENU  ^v Move  <> Change", "CÀI ĐẶT  ^v Chọn  <> Đổi" },
    { "STATUS", "TRẠNG THÁI" },
    { "BATTERY", "PIN" },
    { "POWER OFF", "TẮT MÁY" },
    { "RESET PAIRING", "ĐẶT LẠI GHÉP NỐI" },
    /* Pages, their columns lined up as in the English */
    { "Wi-Fi %s\nIP    %s\nLink  %s\nMuse  %s\nPhone %s\nPower %s\nVer   %s",
      "Wi-Fi %s\nIP    %s\nLink  %s\nMuse  %s\nĐT    %s\nNguồn %s\nBản   %s" },
    { "off", "tắt" },
    { "offline", "mất mạng" },
    { "Connected", "Đã kết nối" },
    { "Starting", "Đang khởi động" },
    { "Ready to pair", "Chờ ghép nối" },
    { "App connected", "App đã kết nối" },
    { "Confirm pairing", "Xác nhận ghép nối" },
    { "Connecting", "Đang kết nối" },
    { "Online", "Trực tuyến" },
    { "Offline", "Ngoại tuyến" },
    { "Error", "Lỗi" },
    { "Not set up", "Chưa cài" },
    { "Saved", "Đã lưu" },
    { "Can't connect", "Không kết nối được" },
    { "Unplug USB to\nmeasure how\nlong the\nbattery lasts.", "Rút USB để\nđo xem pin\ndùng được\nbao lâu." },
    { "%s %s\nBatt  %d>%d%%\nRate  %s\nFull  %s\nOff   %s\nSleep %s\nWakes %s\nBusy  %s",
      "%s %s\nPin   %d>%d%%\nHao   %s\nĐầy   %s\nTắt   %s\nNgủ   %s\nThức  %s\nBận   %s" },
    { "On batt", "Dùng pin" },
    { "Last run", "Lần trước" },
    { "Turn Muse off?\n\nPress the %s button to turn it back on.", "Tắt Muse?\n\nBấm nút %s để bật lại." },
    { "Forget Wi-Fi and the Muse app pairing, then restart?", "Quên Wi-Fi và ghép nối app Muse, rồi khởi động lại?" },
    /* The pairing card */
    { "Pairing code", "Mã ghép nối" },
    { "Enter on phone", "Nhập trên điện thoại" },
    { "Enter it on your phone", "Nhập mã trên điện thoại" },
    { "Tap screen", "Chạm màn hình" },
    { "Tap to confirm pairing", "Chạm để xác nhận ghép nối" },
    { "Press", "Bấm" },
    { "Press button", "Bấm nút" },
    { "%s button", "Nút %s" },
    { "Press the %s button", "Bấm nút %s" },
    { "Muse app", "App Muse" },
    { "Pair with Muse app", "Ghép nối với app Muse" },
};

#elif CONFIG_VOICE_UI_LANG_PT_BR
/* Short names, upper case like the English: they head the screen. No
 * accents, so the unscii status font draws them as it is. */
static const voice_lang_entry_t STATUS[] = {
    { "WAKING UP", "INICIANDO" },
    { "READY", "PRONTO" },
    { "LISTENING", "OUVINDO" },
    { "THINKING", "PENSANDO" },
    { "SPEAKING", "FALANDO" },
    { "ERROR", "ERRO" },
    { "GOODBYE", "TCHAU" },
    { "WI-FI OFF", "WI-FI DESLIGADO" },
    { "SET UP WI-FI", "CONFIGURE O WI-FI" },
    { "NO WI-FI", "SEM WI-FI" },
    { "RECONNECTING", "RECONECTANDO" },
    { "CONNECTING", "CONECTANDO" },
    { "USB POWER", "ENERGIA USB" },
    { "CHARGING %d%%", "CARREGANDO %d%%" },
    { "BATTERY %d%%", "BATERIA %d%%" },
};

/* Upper case like the English; accented capitals come from the caption
 * font (CONFIG_VOICE_LATIN_FONT). */
static const voice_lang_entry_t MESSAGES[] = {
    /* The voice path */
    { "WAKING UP...", "INICIANDO..." },
    { "LISTENING...", "OUVINDO..." },
    { "RECORDING...", "GRAVANDO..." },
    { "LISTENING %.1fs", "OUVINDO %.1fs" },
    { "RECORDING %.1fs", "GRAVANDO %.1fs" },
    { "SENDING VOICE NOTE", "ENVIANDO ÁUDIO" },
    { "NOTE SENT - WAITING FOR MUSE", "ENVIADO - AGUARDANDO O MUSE" },
    { "HOLD LONGER TO TALK", "SEGURE MAIS PARA FALAR" },
    { "RECORD A LONGER NOTE", "GRAVE UM ÁUDIO MAIS LONGO" },
    { "MICROPHONE ERROR - TRY AGAIN", "ERRO NO MICROFONE - TENTE DE NOVO" },
    { "SET UP MUSE FIRST", "CONFIGURE O MUSE PRIMEIRO" },
    { "NO WI-FI", "SEM WI-FI" },
    { "AUDIO INIT FAILED", "FALHA AO INICIAR O ÁUDIO" },
    { "MUSE HAS AN ANSWER", "O MUSE TEM UMA RESPOSTA" },
    { "NO REPLY YET", "AINDA SEM RESPOSTA" },
    { "ONE MOMENT...", "UM MOMENTO..." },
    { "INPUT LOST - PRESS AGAIN", "ENTRADA PERDIDA - APERTE DE NOVO" },
    { "MIC BUFFER FULL - RELEASE AND RETRY", "MIC CHEIO - SOLTE E TENTE DE NOVO" },
    { "REPLY MISSED - HOLD TO TRY AGAIN", "RESPOSTA PERDIDA - SEGURE E REPITA" },
    /* Notes saved to send later */
    { "COULDN'T SAVE THE NOTE", "NÃO DEU PARA SALVAR O ÁUDIO" },
    { "SAVED, WILL TRY AGAIN", "SALVO, VOU TENTAR DE NOVO" },
    { "SAVED, SENDS WHEN ONLINE", "SALVO, ENVIA QUANDO TIVER REDE" },
    { "SENDING SAVED NOTE", "ENVIANDO ÁUDIO SALVO" },
    { "SAVED NOTE SENT", "ÁUDIO SALVO ENVIADO" },
    { "COULDN'T SEND A SAVED NOTE", "NÃO DEU PARA ENVIAR O ÁUDIO SALVO" },
    { "SAVED NOTE: WILL TRY AGAIN", "ÁUDIO SALVO: VOU TENTAR DE NOVO" },
    { "NOTES STILL WAITING TO SEND", "ÁUDIOS AINDA AGUARDANDO ENVIO" },
    { "MAY HAVE SENT - SEE MUSE APP", "PODE TER SIDO ENVIADO: VEJA NO APP" },
    /* A turn that failed */
    { "CAN'T REACH MUSE", "SEM CONEXÃO COM O MUSE" },
    { "MUSE NOT SET UP", "MUSE NÃO CONFIGURADO" },
    { "LOST CONNECTION TO MUSE", "CONEXÃO COM O MUSE PERDIDA" },
    { "NO REPLY FROM MUSE", "O MUSE NÃO RESPONDEU" },
    { "DIDN'T CATCH THAT", "NÃO ENTENDI, FALE DE NOVO" },
    { "MUSE STOPPED LISTENING", "O MUSE PAROU DE OUVIR" },
    { "MUSE COULDN'T LISTEN", "O MUSE NÃO CONSEGUIU OUVIR" },
    { "MUSE DIDN'T TAKE IT", "O MUSE NÃO RECEBEU" },
    { "INTERRUPTED", "INTERROMPIDO" },
    { "CANCELLED", "CANCELADO" },
    { "SETTINGS CHANGED", "CONFIGURAÇÕES ALTERADAS" },
    { "REPLY TOO LONG", "RESPOSTA LONGA DEMAIS" },
    { "REPLY TOO LONG: SEE MUSE APP", "RESPOSTA LONGA: VEJA NO APP" },
    { "REPLY BUFFER LIMIT - TRY AGAIN", "LIMITE DE RESPOSTA - TENTE DE NOVO" },
    { "MUSE REPLY ACCESS DENIED (403)", "ACESSO NEGADO PELO MUSE (403)" },
    { "MUSE REPLY AUTH REQUIRED (401)", "O MUSE PEDIU LOGIN (401)" },
    { "CAN'T SUBSCRIBE TO MUSE", "SEM RECEBER MENSAGENS DO MUSE" },
    { "CAN'T KEEP UP", "NÃO ESTOU DANDO CONTA" },
    { "OUT OF MEMORY", "SEM MEMÓRIA" },
    /* Live calls */
    { "CONNECTING TO MUSE...", "CONECTANDO AO MUSE..." },
    { "HANGING UP...", "DESLIGANDO..." },
    { "HOLD YELLOW TO TALK", "SEGURE O AMARELO PARA FALAR" },
    { "IN A CALL - PRESS TO HANG UP", "EM CHAMADA - APERTE P/ DESLIGAR" },
    /* Buttons and power */
    { "SPEAKER ON", "ALTO-FALANTE LIGADO" },
    { "SPEAKER OFF", "ALTO-FALANTE DESLIGADO" },
    { "HOLD TO MUTE", "SEGURE PARA SILENCIAR" },
    { "HOLD TO UNMUTE", "SEGURE PARA ATIVAR O SOM" },
    { "HOLD TO POWER OFF", "SEGURE PARA DESLIGAR" },
    { "GOODBYE!", "TCHAU!" },
    { "COULDN'T POWER OFF", "NÃO DEU PARA DESLIGAR" },
    { "PHONE SETUP ON", "CONFIG. PELO CELULAR LIGADA" },
    { "PHONE SETUP: %s", "CONFIG. CELULAR: %s" },
    { "PHONE SETUP OFF", "CONFIG. PELO CELULAR DESLIGADA" },
    { "RESETTING...", "REDEFININDO..." },
    { "RESTARTING...", "REINICIANDO..." },
};

/* The button menu (voice_menu.c), the pairing card (voice_ui.c), the latest
 * reply page and the touch settings pages: sentence case, in Montserrat
 * with its Portuguese letters (fonts/voice_font_pt_<px>.c). */
static const voice_lang_entry_t MENU[] = {
    /* Rows */
    { "Volume", "Volume" },
    { "Speaker", "Alto-falante" },
    { "Brightness", "Brilho" },
    { "Mic gain", "Ganho do mic" },
    { "Auto-sleep", "Repouso automático" },
    { "Text size", "Tamanho do texto" },
    { "Phone setup", "Config. pelo celular" },
    { "Status", "Status" },
    { "Battery", "Bateria" },
    { "Reset pairing", "Refazer pareamento" },
    { "Screen off", "Apagar a tela" },
    { "Power off", "Desligar" },
    { "Close menu", "Fechar menu" },
    /* What the talk button does */
    { "Change", "Mudar" },
    { "Toggle", "Alternar" },
    { "Open", "Abrir" },
    { "Select", "Escolher" },
    { "Close", "Fechar" },
    { "Back", "Voltar" },
    { "Reset", "Redefinir" },
    { "Cancel", "Cancelar" },
    { "Esc Back", "Esc Voltar" },
    { "Esc Cancel", "Esc Cancelar" },
    { LV_SYMBOL_DOWN " Down", LV_SYMBOL_DOWN " Descer" },
    { "Down " LV_SYMBOL_RIGHT, "Descer " LV_SYMBOL_RIGHT },
    /* Values */
    { "On", "Ligado" },
    { "Off", "Desligado" },
    { "Not set", "Não definido" },
    { "Joining", "Entrando" },
    { "Failed", "Falhou" },
    { "Not found", "Não encontrada" },
    { "Never", "Nunca" },
    { "30 s", "30 s" },
    { "1 min", "1 min" },
    { "2 min", "2 min" },
    { "5 min", "5 min" },
    { "10 min", "10 min" },
    { "Small", "Pequeno" },
    { "Medium", "Médio" },
    { "Large", "Grande" },
    { "Extra small", "Muito pequeno" },
    { "Extra large", "Muito grande" },
    { "Custom", "Personalizado" },
    /* Titles, upper case */
    { "MENU", "MENU" },
    { "MENU  ^v Move  <> Change", "MENU  ^v Mover  <> Mudar" },
    { "STATUS", "STATUS" },
    { "BATTERY", "BATERIA" },
    { "POWER OFF", "DESLIGAR" },
    { "RESET PAIRING", "REFAZER PAREAMENTO" },
    /* Pages, their columns lined up as in the English */
    { "Wi-Fi %s\nIP    %s\nLink  %s\nMuse  %s\nPhone %s\nPower %s\nVer   %s", "Wi-Fi %s\nIP    %s\nLink  %s\nMuse  %s\nCel   %s\nEnerg %s\nVer   %s" },
    { "off", "desl." },
    { "offline", "offline" },
    { "Connected", "Conectado" },
    { "Starting", "Iniciando" },
    { "Ready to pair", "Pronto para parear" },
    { "App connected", "App conectado" },
    { "Confirm pairing", "Confirme o pareamento" },
    { "Connecting", "Conectando" },
    { "Online", "Online" },
    { "Offline", "Offline" },
    { "Error", "Erro" },
    { "Not set up", "Não configurado" },
    { "Saved", "Salvo" },
    { "Can't connect", "Sem conexão" },
    { "Unplug USB to\nmeasure how\nlong the\nbattery lasts.", "Tire o USB\npara medir\nquanto a\nbateria dura." },
    { "%s %s\nBatt  %d>%d%%\nRate  %s\nFull  %s\nOff   %s\nSleep %s\nWakes %s\nBusy  %s", "%s %s\nBat   %d>%d%%\nTaxa  %s\nCheia %s\nApag  %s\nSono  %s\nAcord %s\nOcup  %s" },
    { "On batt", "Na bateria" },
    { "Last run", "Última" },
    { "Turn Muse off?\n\nPress the %s button to turn it back on.", "Desligar o Muse?\n\nAperte o botão %s para religar." },
    { "Forget Wi-Fi and the Muse app pairing, then restart?", "Esquecer o Wi-Fi e o pareamento do app Muse e reiniciar?" },
    /* The pairing card */
    { "Pairing code", "Código de pareamento" },
    { "Enter on phone", "Digite no celular" },
    { "Enter it on your phone", "Digite no seu celular" },
    { "Tap screen", "Toque na tela" },
    { "Tap to confirm pairing", "Toque para confirmar" },
    { "Press", "Aperte" },
    { "Press button", "Aperte o botão" },
    { "%s button", "Botão %s" },
    { "Press the %s button", "Aperte o botão %s" },
    { "Muse app", "App Muse" },
    { "Pair with Muse app", "Parear com o app Muse" },
    /* The latest reply page (voice_latest_reply.c) */
    { "LATEST REPLY", "ÚLTIMA RESPOSTA" },
    { "No reply yet", "Ainda sem resposta" },
    { "New reply", "Nova resposta" },
    { "Latest reply unavailable", "Última resposta indisponível" },
    /* The touch settings pages (voice_settings_ui.c) */
    { "SETTINGS", "CONFIGURAÇÕES" },
    { "Run apps", "Rodar apps" },
    { "Apps", "Apps" },
    { "Muse", "Muse" },
    { "Bluetooth", "Bluetooth" },
    { "Screen", "Tela" },
    { "Sound", "Som" },
    { "Sleep", "Repouso" },
#if CONFIG_VOICE_VIDEO
    { "Phone camera", "Câmera do celular" },
    { "Starting video", "Iniciando vídeo" },
    { "Waiting for phone video", "Aguardando o vídeo do celular" },
    { "Open a camera sender on this Wi-Fi", "Abra um app de câmera nesta rede Wi-Fi" },
#endif
    { "Not nearby", "Fora de alcance" },
    { "Mic only", "Só microfone" },
    { "No audio", "Sem áudio" },
    { "Vol %d%%", "Vol %d%%" },
    { "Muted", "Mudo" },
    { "Ready", "Pronto" },
#if CONFIG_VOICE_VIDEO
    { "No phone", "Sem celular" },
#endif
    { "30 seconds", "30 segundos" },
    { "1 minute", "1 minuto" },
    { "2 minutes", "2 minutos" },
    { "5 minutes", "5 minutos" },
    { "10 minutes", "10 minutos" },
    { "Show", "Mostrar" },
    { "Hide", "Ocultar" },
    { "Password", "Senha" },
    { "Empty if it's open", "Vazio se for aberta" },
    { "Other network", "Outra rede" },
    { "Network name", "Nome da rede" },
    { "Saved networks", "Redes salvas" },
    { "Tap to forget", "Toque para esquecer" },
    { "Hidden", "Oculta" },
    { "saved", "salva" },
    { "secured", "protegida" },
    { "open", "aberta" },
    { "saved  ", "salva  " },
    { "open  ", "aberta  " },
    { "No networks found", "Nenhuma rede encontrada" },
    { "WI-FI", "WI-FI" },
    { LV_SYMBOL_REFRESH "  Scan for networks", LV_SYMBOL_REFRESH "  Procurar redes" },
    { "Other network...", "Outra rede..." },
    { "MAC address", "Endereço MAC" },
    { "Remembers up to 8 networks and joins the strongest one in range. Tap a saved one twice to forget it.", "Lembra até 8 redes e entra na de sinal mais forte. Toque duas vezes numa rede salva para esquecê-la." },
    { "Wi-Fi is off", "Wi-Fi desligado" },
    { "No saved networks. Scan and pick one.", "Nenhuma rede salva. Procure e escolha uma." },
    { "Joining %s\n%s", "Entrando em %s\n%s" },
    { "Connected to %s\n%s", "Conectado a %s\n%s" },
    { "Connected to %s\n%s  -  %d dBm", "Conectado a %s\n%s  -  %d dBm" },
    { "No saved network nearby\nLooking again within a minute", "Nenhuma rede salva por perto\nProcurando de novo em até 1 minuto" },
    { "New network not found", "Nova rede não encontrada" },
    { "Incompatible Wi-Fi security", "Segurança Wi-Fi incompatível" },
    { "Check Wi-Fi password and security", "Confira a senha e a segurança do Wi-Fi" },
    { "New network did not assign an IP address", "A nova rede não atribuiu um endereço IP" },
    { "Wi-Fi join timed out", "Tempo de conexão ao Wi-Fi esgotado" },
    { "Could not save Wi-Fi settings", "Não foi possível salvar as configurações de Wi-Fi" },
    { "Wi-Fi settings unchanged", "Configurações de Wi-Fi mantidas" },
    { "Couldn't join %s\n%s", "Não deu para entrar em %s\n%s" },
    { "Scanning...", "Procurando..." },
    { "PROXY", "PROXY" },
    { "Configure Proxy", "Configurar proxy" },
    { "Port", "Porta" },
    { "Username", "Usuário" },
    { "Save", "Salvar" },
    { "Proxy server", "Servidor proxy" },
    { "Host name or IP", "Nome do host ou IP" },
    { "Proxy port", "Porta do proxy" },
    { "Proxy username", "Usuário do proxy" },
    { "Proxy password", "Senha do proxy" },
    { "Invalid; select mode", "Inválido; escolha o modo" },
    { "Check server, port and authentication", "Confira servidor, porta e autenticação" },
    { "Saving...", "Salvando..." },
    { "Save failed; try again", "Não deu para salvar; tente de novo" },
    { "Busy or network forgotten; try again", "Ocupado ou rede esquecida; tente de novo" },
    { "Cloud connections use this network's proxy. Local traffic stays direct.", "As conexões com a nuvem usam o proxy desta rede. O tráfego local continua direto." },
    { "SDK token", "Token do SDK" },
    { "Empty keeps the current one; a new one restarts", "Vazio mantém o atual; um novo reinicia" },
    { "Muse server", "Servidor do Muse" },
    { "Empty for the default", "Vazio para o padrão" },
    { "VM ID", "ID da VM" },
    { "Optional", "Opcional" },
    { "Device token", "Token do aparelho" },
    { "Empty keeps the current one", "Vazio mantém o atual" },
    { "Resetting...", "Redefinindo..." },
    { "Tap again to reset", "Toque de novo para redefinir" },
    { "MUSE", "MUSE" },
    { "Server", "Servidor" },
    { "Test connection", "Testar conexão" },
    { "Pair with the Muse app to use your account; a device token here overrides it, and a long one is easier to send over Bluetooth. The VM ID picks one of your VMs. The SDK token is from gadgets.muse.ai; one set here replaces the firmware's. Reset pairing forgets Wi-Fi and the app pairing, then restarts.", "Pareie com o app Muse para usar sua conta; um token do aparelho aqui tem prioridade, e um longo é mais fácil de enviar por Bluetooth. O ID da VM escolhe uma das suas VMs. O token do SDK vem de gadgets.muse.ai; um definido aqui substitui o do firmware. Refazer pareamento esquece o Wi-Fi e o pareamento do app e reinicia." },
    { "not paired", "não pareado" },
    { "paired", "pareado" },
    { "paired with another SDK token, pair again to use this one", "pareado com outro token do SDK; pareie de novo para usar este" },
    { "Muse app: %s\n%s", "App Muse: %s\n%s" },
    { "Set here", "Definido aqui" },
    { "Set", "Definido" },
    { "Not a token", "Não é um token" },
    { "Not allowed", "Não permitido" },
    { "BLUETOOTH", "BLUETOOTH" },
    { "Forget paired phones", "Esquecer celulares pareados" },
    { "When on, Muse is visible to phones nearby. Open tools/voice/ble_setup.html in Chrome, connect, and enter the code Muse shows to pair.", "Ligado, o Muse fica visível para celulares próximos. Abra tools/voice/ble_setup.html no Chrome, conecte e digite o código que o Muse mostrar para parear." },
    { "Visible as %s", "Visível como %s" },
    { "Phone connected\n%s", "Celular conectado\n%s" },
    { "Paired", "Pareado" },
    { "Waiting for pairing", "Aguardando pareamento" },
    { "SCREEN", "TELA" },
    { "SOUND", "SOM" },
    { "Voice notes", "Mensagens de voz" },
    { "Off: hold yellow to talk live, release to listen; blue ends the call. On: hold yellow to send a voice note. Applies to the next call.", "Desligado: segure o amarelo para falar ao vivo, solte para ouvir; o azul encerra a chamada. Ligado: segure o amarelo para mandar uma mensagem de voz. Vale a partir da próxima chamada." },
    { "Mic level", "Nível do mic" },
    { "Talk at arm's length: the bar should reach green (-30 to -15 dBFS) without going orange.", "Fale a um braço de distância: a barra deve chegar ao verde (-30 a -15 dBFS) sem passar para o laranja." },
    { "AUTO-SLEEP", "REPOUSO" },
    { "Turn the screen off after this much idle time:", "Apagar a tela após este tempo de inatividade:" },
    { LV_SYMBOL_EYE_CLOSE "  Sleep now", LV_SYMBOL_EYE_CLOSE "  Apagar agora" },
    { "Tap the screen or press either button to wake.", "Toque na tela ou aperte um botão para acordar." },
    { "Used", "Usado" },
    { "A full charge", "Carga completa" },
    { "Chip asleep", "Chip dormindo" },
    { "Wakes", "Despertares" },
    { "CPU busy", "CPU ocupada" },
    { LV_SYMBOL_REFRESH "  Start over", LV_SYMBOL_REFRESH "  Recomeçar" },
    { "Measures from unplugging USB until it's plugged back in. The gauge moves in 1% steps, so give it a few hours. Chip asleep is time in light sleep; CPU busy is time a core was running a task.", "Mede do momento em que o USB sai até ele voltar. O medidor anda de 1% sem frações, então espere algumas horas. Chip dormindo é o tempo em sono leve; CPU ocupada é o tempo em que um núcleo executou uma tarefa." },
    { "%d h %d min", "%d h %d min" },
    { "%d min", "%d min" },
    { "No battery", "Sem bateria" },
    { "Unplug USB to start measuring.", "Tire o USB para começar a medir." },
    { "On battery for %s", "Na bateria há %s" },
    { "Last run: %s on battery", "Última vez: %s na bateria" },
    { "None", "Nada" },
    { "lasts ~%d h", "dura ~%d h" },
    { "measuring", "medindo" },
    { "%d%% so far", "%d%% até agora" },
    { "Also kept awake by: %s", "Também acordado por: %s" },
    { "POWER", "ENERGIA" },
    { "Power the device off completely?", "Desligar o aparelho por completo?" },
    { LV_SYMBOL_POWER "  Power off", LV_SYMBOL_POWER "  Desligar" },
    { LV_SYMBOL_REFRESH "  Restart", LV_SYMBOL_REFRESH "  Reiniciar" },
    { "Tap the screen to turn it back on.", "Toque na tela para religar." },
    { "Press the %s button to turn it back on. To just turn the screen off, press the %s button.", "Aperte o botão %s para religar. Para só apagar a tela, aperte o botão %s." },
    { "Press the %s button to turn it back on.", "Aperte o botão %s para religar." },
};
#endif /* language tables */

const char *voice_lang_status(const char *en)
{
    return lookup(STATUS, sizeof(STATUS) / sizeof(STATUS[0]), en);
}

const char *voice_lang_message(const char *en)
{
    return lookup(MESSAGES, sizeof(MESSAGES) / sizeof(MESSAGES[0]), en);
}

const char *voice_lang_menu(const char *en)
{
    return lookup(MENU, sizeof(MENU) / sizeof(MENU[0]), en);
}

/* LVGL's Montserrat has ASCII and its symbols; fonts/voice_font_vi_<px>.c has
 * Montserrat's Vietnamese letters at the same size and baseline, and
 * fonts/voice_font_pt_<px>.c its Portuguese ones (with 16 px for the touch
 * settings pages). */
#if CONFIG_VOICE_UI_LANG_VI
#define LANG_FONT(px) voice_font_vi_##px
#else
#define LANG_FONT(px) voice_font_pt_##px
#define LANG_FONT_16 1
#endif
#if LV_FONT_MONTSERRAT_12
LV_FONT_DECLARE(LANG_FONT(12))
#endif
LV_FONT_DECLARE(LANG_FONT(14))
#if LANG_FONT_16 && LV_FONT_MONTSERRAT_16
LV_FONT_DECLARE(LANG_FONT(16))
#endif
LV_FONT_DECLARE(LANG_FONT(20))
LV_FONT_DECLARE(LANG_FONT(28))

const lv_font_t *voice_lang_montserrat(const lv_font_t *font)
{
    static const struct {
        const lv_font_t *base, *letters;
    } SIZES[] = {
#if LV_FONT_MONTSERRAT_12
        { &lv_font_montserrat_12, &LANG_FONT(12) },
#endif
        { &lv_font_montserrat_14, &LANG_FONT(14) },
#if LANG_FONT_16 && LV_FONT_MONTSERRAT_16
        { &lv_font_montserrat_16, &LANG_FONT(16) },
#endif
        { &lv_font_montserrat_20, &LANG_FONT(20) },
        { &lv_font_montserrat_28, &LANG_FONT(28) },
    };
    static lv_font_t copies[sizeof(SIZES) / sizeof(SIZES[0])];
    for (size_t i = 0; i < sizeof(SIZES) / sizeof(SIZES[0]); i++) {
        if (font == SIZES[i].base) {
            if (!copies[i].get_glyph_dsc) {
                copies[i] = *font;
                copies[i].fallback = SIZES[i].letters;
            }
            return &copies[i];
        }
    }
    return font;
}
#else
const char *voice_lang_status(const char *en)
{
    return en;
}

const char *voice_lang_message(const char *en)
{
    return en;
}

const char *voice_lang_menu(const char *en)
{
    return en;
}

#if !CONFIG_VOICE_UI_FREEINK
const lv_font_t *voice_lang_montserrat(const lv_font_t *font)
{
    return font;
}
#endif
#endif

#if !CONFIG_VOICE_UI_FREEINK
#if CONFIG_VOICE_LATIN_FONT
LV_FONT_DECLARE(voice_font_latin_16)
#endif

const lv_font_t *voice_lang_label_font(const char *text, const lv_font_t *plain)
{
#if CONFIG_VOICE_CJK_FONT
    if (voice_text_has_cjk(text)) {
        /* The CJK font has no ASCII: a copy that falls back to unscii-16,
         * or with CONFIG_VOICE_LATIN_FONT to the accented font (ASCII
         * included), draws a mixed label's other letters too. */
        static lv_font_t cjk_fb;
        if (!cjk_fb.get_glyph_dsc) {
            cjk_fb = LABEL_CJK_FONT;
#if CONFIG_VOICE_LATIN_FONT
            cjk_fb.fallback = &voice_font_latin_16;
#else
            cjk_fb.fallback = &lv_font_unscii_16;
#endif
        }
        return &cjk_fb;
    }
#endif
#if CONFIG_VOICE_LATIN_FONT
    if (voice_text_has_latin(text)) {
        return &voice_font_latin_16;
    }
#endif
    (void)text;
    return plain;
}
#endif

#if CONFIG_VOICE_UI_LANG_PT_BR && !CONFIG_VOICE_LOCAL_VOICE
/* The letters fonts/voice_font_pt_<px>.c and the caption font have. */
static bool pt_letter(uint32_t c)
{
    static const char LETTERS[] = "ÀÁÂÃÇÉÊÍÓÔÕÚÜàáâãçéêíóôõúü";
    const unsigned char *p = (const unsigned char *)LETTERS;
    while (*p) {
        uint32_t l = ((uint32_t)(p[0] & 0x1F) << 6) | (p[1] & 0x3F);
        if (l == c) {
            return true;
        }
        p += 2;
    }
    return false;
}
#endif

bool voice_lang_showable(const char *text)
{
#if CONFIG_VOICE_LOCAL_VOICE
    return voice_text_has_cjk(text);
#elif CONFIG_VOICE_UI_LANG_PT_BR
    bool accented = false;
    for (const unsigned char *p = (const unsigned char *)text; *p;) {
        if (*p < 0x80) {
            p++;
        } else if ((p[0] & 0xE0) == 0xC0 && (p[1] & 0xC0) == 0x80
                   && pt_letter(((uint32_t)(p[0] & 0x1F) << 6) | (p[1] & 0x3F))) {
            accented = true;
            p += 2;
        } else {
            return false;   /* anything else is folded to ASCII, as before */
        }
    }
    return accented;
#else
    (void)text;
    return false;
#endif
}
