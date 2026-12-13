/*
 * player —— 播放命令层实现
 *
 * 任务模型：一条命令队列 + 一个 player 任务（core 0, prio 5）。
 *   - core 0 是故意的：命令里会做 HTTP（拉歌单 / 打开流），那可能阻塞几百毫秒；
 *     UI 在 core 1，不能被网络阻塞（方案里的"避免 UI 卡顿四条硬措施"之③）。
 *   - player 任务不碰 LVGL，只改 app_core 里的状态快照，UI 自己定时来读。
 *
 * 位置/暂停等高频状态不在这里，UI 直接读 audio_engine 的原子量。
 */
#include <string.h>
#include <stdlib.h>
#include <inttypes.h>
#include "player.h"
#include "player_remote.h"
#include "player_bt.h"
#include "app_core.h"
#include "audio_engine.h"
#include "board.h"
#include "settings.h"
#include "store.h"
#include "qqmusic.h"
#include "cJSON.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"

static const char *TAG = "player";

/* ⚠️ 2026-10-17 从 6144 提到 10240。
 *
 * 原因：设备=服务器时，player 任务里要**同步发 HTTP**（remote_sync 拉状态、
 * 命令转发），esp_http_client 一次要吃掉 3~4KB 栈；而 player 任务本来就不宽裕。
 * 实测证据：新固件开机 6.2 秒 panic（黑匣子 reset_reason=4），正好是第一次
 * remote_sync 的时间点；v2-pcb 分支当初也因为栈不够把这里提到过 10240，同一个病。
 * 代价：内部 SRAM 多 4KB（这块板最紧的资源），但播放本身在 PSRAM，实测仍有余量。 */
#define PLAYER_TASK_STACK 10240
#define PLAYER_TASK_PRIO  5
#define PLAYER_TASK_CORE  0

/* ---- M6 落盘（cache 分区）----
 * 文件名必须严格 8.3（FATFS 关着长文件名），理由见 store.h。
 * 键名故意用单字母：这些文件每次换歌/收藏都可能重写一遍，省一半字节。 */
#define F_RECENT  "RECENT.RC"
#define F_STAR    "STAR.SC"
#define F_PEND    "PEND.OP"

/* 序列化缓冲：64 首 × 最坏 ~560 字节 ≈ 36KB，留点余量。
 * 读和写共用一份（都在 player 任务里，天然串行）。 */
#define JSON_BUF  (40 * 1024)

#define RECENT_SAVE_MS   10000   /* 最近播放：变了 10 秒后才落盘（掉电最多丢这一小段） */
#define STAR_SAVE_MS     10000
#define STAR_REFRESH_MS  120000  /* 收藏列表多久算"过期，该跟服务器对一次" */
#define PEND_RETRY_MS    60000   /* 待重试收藏操作的退避间隔 */
#define RESUME_SAVE_MS   20000   /* 续播位置写 NVS 的最小间隔（别把 NVS 写爆） */

typedef enum {
    CMD_NEXT = 0, CMD_PREV, CMD_TOGGLE, CMD_PLAY_INDEX, CMD_SET_SOURCE,
    CMD_STAR, CMD_VOLUME, CMD_RESTART, CMD_MUTE, CMD_BRIGHT,
    CMD_SEEK, CMD_PLAY_ID, CMD_STAR_ID,
    CMD_RESUME, CMD_STAR_REFRESH,
    CMD_SEARCH,               /* M8：屏上搜索 */
    CMD_SET_BACK,             /* 换「来源」= Navidrome / QQ 音乐 */
    CMD_OUT,                  /* 切「播放设备」= 本机 / 服务器 / 蓝牙音箱 */
    CMD_BT_SCAN,              /* 蓝牙配对页：让服务器开始扫描 */
    CMD_BT_REFRESH,           /* 蓝牙配对页：刷新设备列表 */
    CMD_BT_CONNECT,           /* 蓝牙配对页：连接选中音箱 */
} cmd_kind_t;

typedef struct {
    cmd_kind_t kind;
    int        iarg;      /* PLAY_INDEX: 下标；SET_SOURCE: 来源；VOLUME: 音量；SEEK: 毫秒 */
    bool       barg;      /* SET_SOURCE: autoplay；STAR: on */
    int        iarg2;     /* SET_SOURCE: dir */
    char       sid[48];   /* PLAY_ID / STAR_ID: 歌曲 id */
    char       query[64]; /* SEARCH: 搜索词（拼音模式下来的是汉字，UTF-8 最多 ~20 字） */
    char       bt_addr[24];/* BT_CONNECT: 目标音箱 MAC */
    sub_song_t meta;      /* PLAY_ID: 前端带来的元数据（id 非空就用它，免一次网络往返） */
} player_cmd_t;

static QueueHandle_t     s_q;
static SemaphoreHandle_t s_lock;          /* 保护 s_queue[] / s_index / s_count / s_recent */

static sub_song_t       *s_queue;         /* PSRAM，PLAYER_QUEUE_MAX 首 */
static int               s_count;
static int               s_index = -1;
static uint32_t          s_queue_gen;
static player_src_t      s_src = PLAYER_SRC_RANDOM;

/* ---- 「来源」（后端）与每个后端各自的「模式」----
 * s_src 是 Navidrome 的模式（老代码一直用它），s_qq_mode 是 QQ 的模式。
 * 两个分开存是为了"每个后端记住自己上次的模式"：切到 QQ 再切回来，
 * Navidrome 那边还是原来那个模式，而不是被重置。 */
static player_back_t     s_back    = PLAYER_BACK_NAV;
static int               s_qq_mode = QQ_MODE_FAV;

/* 「收藏」模式跳过前 N 首 —— 给 QQ「我喜欢」里的**置顶歌**用。
 * 用户的需求原话：他 QQ 音乐里置顶了 5 首，希望设备进收藏模式时**直接播第 6 首**。
 * ★ 队列**不变**（置顶那几首还在列表里，想听随时能点），只改"起播位置"——
 *   这样既不破坏列表，也不影响用户手动选歌。 */
static int               s_fav_skip = 5;

/* 最近播放：环形缓冲，[0] 是最新的 */
static sub_song_t       *s_recent;
static int               s_recent_n;
static volatile bool     s_recent_dirty;      /* 有变化还没落盘 */
static int64_t           s_recent_dirty_ms;   /* 第一次发现有变化的时间（0 = 还没发现） */
static bool              s_recent_loaded;     /* 本次开机从 cache 恢复过 */

/* 收藏的本地镜像（M6）：Navidrome 是权威，这里是"快照 + 离线也能看"。
 * 真正的一致性靠两件事：① 每次改动都推服务器；② 推不出去就排队重试。 */
static sub_song_t       *s_starred;
static int               s_starred_n;
static volatile uint32_t s_starred_gen;       /* 列表内容变化计数（网页据此重拉） */
static int64_t           s_starred_ok_ms = -1;/* 上次成功跟服务器对上（<0 = 本次开机还没成功过） */
static bool              s_starred_dirty;
static int64_t           s_starred_dirty_ms;

/* 离线时攒下的收藏操作（同上，去重后的"最终意图"） */
typedef struct { char id[48]; bool on; } star_op_t;
static star_op_t        *s_pend;
static int               s_pend_n;
static int64_t           s_pend_try_ms;

/* 落盘用的临时缓冲：持锁只做 memcpy，写 flash 在放锁之后 ——
 * 不然 UI 读"最近播放"会被几十毫秒的 flash 写挡住。
 * 四个缓冲一起分配、一起失败，所以用 s_persist_ok 一个标志统一判断，
 * 免得每个入口都写四遍 !NULL（漏一处就是开机就崩的空指针）。 */
static sub_song_t       *s_snap;
static char             *s_json;
static bool              s_persist_ok;

static int64_t           s_resume_ms;     /* 上次写续播位置的时间 */

/* ---- M8：搜索结果快照 ----
 * 独立于播放队列：搜索不动队列，选中某首才去播。
 * ⚠️ 网络调用期间**不能持 s_lock**（几百毫秒会挡住 UI 读队列/最近播放），
 *    所以先搜进 s_found_tmp，搜完再持锁整体换过去。 */
static sub_song_t       *s_found;         /* PSRAM，屏幕要显示的结果 */
static sub_song_t       *s_found_tmp;     /* PSRAM，网络直接写这里（不持锁） */
static int               s_found_n;
static volatile uint32_t s_found_gen;
static volatile bool     s_found_busy;
static volatile esp_err_t s_found_err = ESP_OK;
static char              s_found_q[64];

static ae_source_t      *s_cur_src;       /* 当前 HTTP 源（换歌时释放上一首） */
static bool              s_active;        /* 用户意图 = 想让它播 */
static int               s_err_streak;
static int               s_volume = 40;
/* 三种输出各自记音量（用户要求 2026-11-16）：
 *   s_vol_local  —— 本机(ES8388) 自己的音量
 *   s_vol_remote —— 服务器/蓝牙最近一次的音量（真正的 DAC/蓝牙音量存在服务器上，
 *                   服务器按音频目标分别记：volumes.dac / volumes.bt）
 * 切换设备时恢复各自的音量，互不覆盖。 */
static int               s_vol_local = 40;   /* 本机 ES8388 */
static int               s_vol_dac = 30;     /* 服务器 USB DAC */
static int               s_vol_bt = 20;      /* 蓝牙音箱 */
static int               s_vol_remote = 40;  /* 远程模式当前值 */

/* 音量有两份：s_volume 是 player 任务真正写进 ES8388 的值，s_vol_target 是"请求值"。
 * 界面必须看请求值 —— 按键 → 队列 → player 任务 → I2C 是异步的，界面如果读 s_volume，
 * 会慢一拍（按一下加 5，屏幕上还是旧数字）。 */
static volatile int      s_vol_target = 40;
static volatile bool     s_mute_target;   /* 同上：界面读请求值，不等 I2C 写完 */
static volatile int      s_bright_target = 100;
/* 「播放设备」：0=本机 / 1=服务器 / 2=蓝牙音箱（见 player.h 的说明）。
 * UI 直接读它，所以 volatile */
static volatile int      s_out = PLAYER_OUT_LOCAL;
/* 切换失败的目标（0 = 没有）。UI 每 250ms 取一次做 toast —— player 组件不依赖 UI，
 * 而且切换在 player 任务里异步做，没法直接调 ui_toast()。 */
static volatile int      s_out_err;

/* ★ 蓝牙音箱在控制语义上就是"服务器出声"：ESP 照样只当遥控器，
 *   状态/队列/按键全部走 player_remote。所以凡是要判"远程"的地方都用它，
 *   千万别再写 s_out == PLAYER_OUT_SERVER —— 蓝牙会整个漏掉。 */
static bool out_remote(void)
{
    return s_out == PLAYER_OUT_SERVER || s_out == PLAYER_OUT_BT;
}

/* 临时静音解开时，要恢复成"用户是否静音"而不是无条件解开 */
static void restore_mute(void) { board_es8388_mute(board_es8388_is_muted()); }

const char *player_src_name(player_src_t s)
{
    switch (s) {
        case PLAYER_SRC_RECENT:  return "最近播放";
        case PLAYER_SRC_STARRED: return "我的收藏";
        case PLAYER_SRC_RANDOM:  return "随机 30 首";
        default:                 return "?";
    }
}

/* ============================================================ 落盘（cache 分区）
 *
 * 存的是"必要子集"不是整个 sub_song_t：size / suffix 只是嗅探与 seek 的提示，
 * 丢了也能靠头几个字节重新嗅出来，所以只在有值时写。
 * 键名是单字母（t=title, a=artist, b=album, c=cover, d=duration, z=size,
 * x=suffix, s=starred, k=后端）—— 文件每次换歌都要重写整份，能省一半体积。
 *
 * ⚠️ k（后端）**只在不是 Navidrome 时才写** —— 这样：
 *   · 老格式文件（没有 k）读回来 back=0=Navidrome，**历史收藏/最近播放不会丢也不会错**；
 *   · 绝大多数情况（Navidrome 用户）文件体积一点没变。
 */

static void song_to_json(cJSON *arr, const sub_song_t *s)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "id", s->id);
    cJSON_AddStringToObject(o, "t",  s->title);
    cJSON_AddStringToObject(o, "a",  s->artist);
    cJSON_AddStringToObject(o, "b",  s->album);
    cJSON_AddStringToObject(o, "c",  s->cover);
    cJSON_AddNumberToObject(o, "d",  s->duration_s);
    if (s->size)        cJSON_AddNumberToObject(o, "z", (double)s->size);
    if (s->suffix[0])   cJSON_AddStringToObject(o, "x", s->suffix);
    if (s->starred)     cJSON_AddBoolToObject(o, "s", true);
    if (s->back)        cJSON_AddNumberToObject(o, "k", s->back);
    cJSON_AddItemToArray(arr, o);
}

static bool song_from_json(const cJSON *o, sub_song_t *s)
{
    memset(s, 0, sizeof(*s));
    const cJSON *it = cJSON_GetObjectItem(o, "id");
    if (!cJSON_IsString(it) || it->valuestring[0] == 0) return false;
    strlcpy(s->id, it->valuestring, sizeof(s->id));

    #define GETSTR(k, f) do { const cJSON *_i = cJSON_GetObjectItem(o, k); \
        if (cJSON_IsString(_i)) strlcpy(s->f, _i->valuestring, sizeof(s->f)); } while (0)
    GETSTR("t", title);  GETSTR("a", artist); GETSTR("b", album);
    GETSTR("c", cover);  GETSTR("x", suffix);
    #undef GETSTR

    const cJSON *j = cJSON_GetObjectItem(o, "d");
    if (cJSON_IsNumber(j)) s->duration_s = (uint32_t)j->valuedouble;
    j = cJSON_GetObjectItem(o, "z");
    if (cJSON_IsNumber(j)) s->size = (uint32_t)j->valuedouble;
    /* 后端：老文件里没有这个键 → 保持 memset 出来的 0 = Navidrome（向后兼容） */
    j = cJSON_GetObjectItem(o, "k");
    if (cJSON_IsNumber(j)) s->back = (uint8_t)j->valuedouble;
    s->starred = cJSON_IsTrue(cJSON_GetObjectItem(o, "s"));
    return true;
}

/* 原子写一份歌曲数组。序列化 + 写盘，**不在锁里做**（会挡住 UI 读列表）。
 * 结果比 JSON_BUF 还大时逐条少存（宁可少几条，也不能写出一个自己读不回来的文件）。 */
static bool list_save(const char *file, const sub_song_t *v, int n)
{
    if (!store_ready() || v == NULL) return false;

    char *js = NULL;
    int m = n;
    while (m >= 0) {
        cJSON *arr = cJSON_CreateArray();
        for (int i = 0; i < m; i++) song_to_json(arr, &v[i]);
        js = cJSON_PrintUnformatted(arr);
        cJSON_Delete(arr);
        if (js == NULL) return false;
        if (strlen(js) < JSON_BUF) break;
        free(js);
        js = NULL;
        if (m == 0) return false;
        m = (m > 8) ? m - 8 : 0;
    }
    if (m < n) ESP_LOGW(TAG, "%s 太大，只存了 %d/%d 条", file, m, n);

    esp_err_t err = store_write(file, js, strlen(js));
    free(js);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "%s 落盘失败: %s", file, esp_err_to_name(err));
        return false;
    }
    return true;
}

static int list_load(const char *file, sub_song_t *out, int max)
{
    if (!store_ready() || s_json == NULL) return 0;
    size_t len = 0;
    if (store_read(file, s_json, JSON_BUF - 1, &len) != ESP_OK) return 0;  /* 没有很正常 */
    s_json[len] = 0;
    cJSON *arr = cJSON_ParseWithLength(s_json, len);
    if (arr == NULL) {
        ESP_LOGE(TAG, "%s 解析失败（%u 字节），当空处理", file, (unsigned)len);
        return 0;
    }
    int n = 0;
    const cJSON *it;
    cJSON_ArrayForEach(it, arr) {
        if (n >= max) break;
        if (song_from_json(it, &out[n])) n++;
    }
    cJSON_Delete(arr);
    return n;
}

/* ---- 最近播放 ---- */

static void recent_save(void)
{
    if (!s_persist_ok) { s_recent_dirty = false; return; }
    int n;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    n = s_recent_n;
    if (n > 0) memcpy(s_snap, s_recent, (size_t)n * sizeof(sub_song_t));
    s_recent_dirty = false;
    xSemaphoreGive(s_lock);

    if (list_save(F_RECENT, s_snap, n)) {
        ESP_LOGI(TAG, "最近播放已落盘（%d 条）", n);
    }
}

/* 变了以后静置一会儿再写：连续换歌（长按 K1）时不会每首写一次 flash */
static void recent_save_tick(void)
{
    if (!s_recent_dirty) {
        s_recent_dirty_ms = 0;
        return;
    }
    int64_t now = esp_timer_get_time() / 1000;
    if (s_recent_dirty_ms == 0) {
        s_recent_dirty_ms = now;
        return;
    }
    if (now - s_recent_dirty_ms < RECENT_SAVE_MS) return;
    recent_save();
}

/* ---- 收藏（本地镜像） ---- */

static void starred_save(void)
{
    if (!store_ready() || !s_persist_ok) return;
    int n;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    n = s_starred_n;
    if (n > 0) memcpy(s_snap, s_starred, (size_t)n * sizeof(sub_song_t));
    s_starred_dirty = false;
    xSemaphoreGive(s_lock);

    if (list_save(F_STAR, s_snap, n)) ESP_LOGI(TAG, "收藏已落盘（%d 首）", n);
}

static void starred_save_tick(void)
{
    if (!s_starred_dirty) {
        s_starred_dirty_ms = 0;
        return;
    }
    int64_t now = esp_timer_get_time() / 1000;
    if (s_starred_dirty_ms == 0) {
        s_starred_dirty_ms = now;
        return;
    }
    if (now - s_starred_dirty_ms < STAR_SAVE_MS) return;
    starred_save();
}

/* ---- 待重试的收藏操作 ---- */

static void pend_save(void)
{
    if (!store_ready() || !s_persist_ok) return;
    int n;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    n = s_pend_n;
    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < n; i++) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "id", s_pend[i].id);
        cJSON_AddBoolToObject(o, "o", s_pend[i].on);
        cJSON_AddItemToArray(arr, o);
    }
    xSemaphoreGive(s_lock);

    char *js = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    if (js == NULL) return;
    store_write(F_PEND, js, strlen(js));
    free(js);
}

static void pend_load(void)
{
    if (!store_ready() || s_json == NULL) return;
    size_t len = 0;
    if (store_read(F_PEND, s_json, JSON_BUF - 1, &len) != ESP_OK) return;
    s_json[len] = 0;
    cJSON *arr = cJSON_ParseWithLength(s_json, len);
    if (arr == NULL) return;
    int n = 0;
    const cJSON *it;
    cJSON_ArrayForEach(it, arr) {
        if (n >= PLAYER_STAR_PEND_MAX) break;
        const cJSON *id = cJSON_GetObjectItem(it, "id");
        if (!cJSON_IsString(id) || id->valuestring[0] == 0) continue;
        strlcpy(s_pend[n].id, id->valuestring, sizeof(s_pend[0].id));
        s_pend[n].on = cJSON_IsTrue(cJSON_GetObjectItem(it, "o"));
        n++;
    }
    cJSON_Delete(arr);
    s_pend_n = n;
}

/* 排一条待重试。同一首只留最后的意图（先收藏又取消 = 什么都不用发） */
static void pend_add(const char *id, bool on)
{
    if (!s_persist_ok) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int at = -1;
    for (int i = 0; i < s_pend_n; i++) {
        if (!strcmp(s_pend[i].id, id)) { at = i; break; }
    }
    if (at >= 0) {
        if (s_pend[at].on == on) { xSemaphoreGive(s_lock); return; }   /* 已经排了同样的 */
        s_pend[at].on = on;
    } else if (s_pend_n < PLAYER_STAR_PEND_MAX) {
        strlcpy(s_pend[s_pend_n].id, id, sizeof(s_pend[0].id));
        s_pend[s_pend_n].on = on;
        s_pend_n++;
    } else {
        xSemaphoreGive(s_lock);
        ESP_LOGW(TAG, "待重试收藏队列满（%d），丢弃这条", PLAYER_STAR_PEND_MAX);
        return;
    }
    xSemaphoreGive(s_lock);
}

/* 把攒下的操作补发出去。成功一条删一条；第一条失败就停（留到下次）。
 * ⚠️ 会做网络请求，只能在 player 任务里调。 */
static void pend_flush(void)
{
    if (!s_persist_ok || s_pend_n == 0) return;
    for (;;) {
        char id[48] = {0};
        bool on;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (s_pend_n == 0) { xSemaphoreGive(s_lock); break; }
        strlcpy(id, s_pend[0].id, sizeof(id));
        on = s_pend[0].on;
        xSemaphoreGive(s_lock);

        esp_err_t err = subsonic_star(id, on);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "收藏操作还是发不出去（剩 %d 条待重试）", player_starred_pending());
            break;
        }
        xSemaphoreTake(s_lock, portMAX_DELAY);
        for (int k = 0; k < s_pend_n - 1; k++) s_pend[k] = s_pend[k + 1];
        s_pend_n--;
        xSemaphoreGive(s_lock);
        ESP_LOGW(TAG, "补发收藏操作：%s %s", on ? "收藏" : "取消收藏", id);
    }
    pend_save();
}

static void pend_retry_tick(void)
{
    if (s_pend_n == 0) return;
    int64_t now = esp_timer_get_time() / 1000;
    if (now - s_pend_try_ms < PEND_RETRY_MS) return;
    s_pend_try_ms = now;
    pend_flush();
}

/* 在本地镜像里落实一次收藏/取消（界面立刻就对，不等服务器）。
 * song 至少要带 id；收藏一首元数据不全的歌时先记 id，等刷新时服务器补全。 */
static void starred_local_apply(const sub_song_t *song, bool on)
{
    if (!s_persist_ok) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);

    int at = -1;
    for (int i = 0; i < s_starred_n; i++) {
        if (!strcmp(s_starred[i].id, song->id)) { at = i; break; }
    }
    if (at >= 0 && !on) {
        for (int k = at; k < s_starred_n - 1; k++) s_starred[k] = s_starred[k + 1];
        s_starred_n--;
    } else if (at >= 0) {
        s_starred[at].starred = true;
        if (at > 0) {                    /* 新收藏的排最前，和 Navidrome 的排序观感一致 */
            sub_song_t t = s_starred[at];
            for (int k = at; k > 0; k--) s_starred[k] = s_starred[k - 1];
            s_starred[0] = t;
        }
    } else if (on && song->title[0] && s_starred_n < PLAYER_STAR_MAX) {
        for (int k = s_starred_n; k > 0; k--) s_starred[k] = s_starred[k - 1];
        s_starred[0] = *song;
        s_starred[0].starred = true;
        s_starred_n++;
    } else if (on) {
        ESP_LOGW(TAG, "收藏的歌 %s 缺元数据，等下次刷新时从服务器补", song->id);
    }

    s_starred_gen++;
    s_starred_dirty = true;
    xSemaphoreGive(s_lock);
}

/* 跟服务器对一次（权威）。成功 = 整个镜像替换掉。只在 player 任务里调。 */
static bool starred_refresh(void)
{
    if (!s_persist_ok) return false;
    int got = 0;
    esp_err_t err = subsonic_get_starred(s_snap, PLAYER_STAR_MAX, &got);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "拉收藏列表失败: %s（继续用本地镜像 %d 首）",
                 esp_err_to_name(err), s_starred_n);
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (got > 0) memcpy(s_starred, s_snap, (size_t)got * sizeof(sub_song_t));
    s_starred_n = got;
    s_starred_gen++;
    s_starred_dirty = true;
    xSemaphoreGive(s_lock);

    s_starred_ok_ms = esp_timer_get_time() / 1000;
    ESP_LOGW(TAG, "收藏列表已同步：%d 首", got);
    return true;
}

/* 需要的话对一次。⚠️ 先补发本地改动再拉，否则拉回来的列表会把本地刚收藏的"吞掉" */
static void starred_ensure(bool force)
{
    int64_t now = esp_timer_get_time() / 1000;
    bool stale = (s_starred_ok_ms < 0) || (now - s_starred_ok_ms > STAR_REFRESH_MS);
    if (!force && !stale && player_starred_pending() == 0) return;
    pend_flush();
    starred_refresh();
}

/* 把镜像拷一份（持锁只做 memcpy） */
static int starred_copy(sub_song_t *out, int max, bool *synced)
{
    if (s_lock == NULL || !s_persist_ok) {
        if (synced) *synced = false;
        return 0;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int n = s_starred_n < max ? s_starred_n : max;
    if (n > 0 && out) memcpy(out, s_starred, (size_t)n * sizeof(sub_song_t));
    int pend = s_pend_n;
    xSemaphoreGive(s_lock);
    if (synced) *synced = (pend == 0 && s_starred_ok_ms >= 0);
    return n;
}

/* ---- 续播位置 ----
 * 只用一个 NVS 键 "resume"，值是 "<歌曲id>|<毫秒>"。为什么打包成一个字符串：
 * 拆成两个键的话，"换成新歌"和"位置归零"是两次写入，中间掉电就会变成
 * "新歌 + 上一首的位置"。一个键一次写入，不存在这种中间态。 */
static void resume_save_now(void)
{
    player_status_t st;
    player_status_get(&st);
    if (st.song_id[0] == 0) return;
    char buf[64];
    snprintf(buf, sizeof(buf), "%.47s|%" PRIu32, st.song_id, audio_engine_position_ms());
    settings_set_str("resume", buf);
}

static void resume_reset(const char *song_id)
{
    char buf[64];
    snprintf(buf, sizeof(buf), "%.47s|0", song_id ? song_id : "");
    settings_set_str("resume", buf);
    s_resume_ms = esp_timer_get_time() / 1000;
}

/* 每 20 秒记一次位置。暂停时不写（位置本来就不动），太靠头尾也不写（没意义）。 */
static void resume_tick(void)
{
    if (!s_active || audio_engine_is_paused()) return;
    if (audio_engine_state() != AE_STATE_PLAYING) return;
    int64_t now = esp_timer_get_time() / 1000;
    if (now - s_resume_ms < RESUME_SAVE_MS) return;

    player_status_t st;
    player_status_get(&st);
    uint32_t pos = audio_engine_position_ms();
    if (st.song_id[0] == 0 || pos < 3000) return;
    if (st.duration_ms > 0 && pos + 5000 > st.duration_ms) return;

    s_resume_ms = now;
    resume_save_now();
    ESP_LOGI(TAG, "续播位置已记：%s @ %" PRIu32 "ms", st.song_id, pos);
}

/* 在【恢复出来的队列】里找上次在放的那首。
 *
 * 为什么是"找"而不是"看第 0 首"：来源也是恢复的（比如"我的收藏"），
 * 但用户上次可能听的是列表里的第 7 首 —— 只看第 0 首的话，重启后会
 * 高高兴兴从第 1 首从头放，等于"恢复了曲目"这件事根本没发生。
 *
 * 返回队列下标（-1 = 上次那首不在这个队列里，调用方从第一首放）；
 * *from_out 是要接的位置（0 = 从头）。位置太靠头/靠尾都只定位不接位置。 */
static int resume_find(int count, uint32_t *from_out)
{
    *from_out = 0;
    char buf[64] = {0};
    if (!settings_get_str("resume", buf, sizeof(buf), "")) return -1;
    char *bar = strchr(buf, '|');
    if (bar == NULL || buf[0] == 0) return -1;
    *bar = 0;
    long pos = strtol(bar + 1, NULL, 10);

    for (int i = 0; i < count; i++) {
        sub_song_t s;
        if (!player_queue_get(i, &s)) break;
        if (strcmp(s.id, buf) != 0) continue;
        if (pos >= 5000 && (s.duration_s == 0 ||
                            (uint64_t)pos + 5000 < (uint64_t)s.duration_s * 1000)) {
            *from_out = (uint32_t)pos;
        }
        return i;
    }
    return -1;
}

/* ============================================================ 最近播放 */

static void recent_push(const sub_song_t *s)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);

    /* ★ 先去重：同一首歌反复播放只保留【最新那一次】。
     *   不去重的话"最近播放"里会出现一串同一首歌（用户实测报的）。
     *   做法：找到旧的那条就地删掉（后面的整体前移），再当新记录插到队首 —— 
     *   位置就自然变成"最近听的排最前"。 */
    int at = -1;
    for (int i = 0; i < s_recent_n; i++) {
        if (!strcmp(s_recent[i].id, s->id)) { at = i; break; }
    }
    if (at >= 0) {
        for (int i = at; i < s_recent_n - 1; i++) s_recent[i] = s_recent[i + 1];
        s_recent_n--;
    }
    if (s_recent_n < PLAYER_RECENT_MAX) s_recent_n++;
    /* 整体后移一格，新的放 [0] */
    for (int i = s_recent_n - 1; i > 0; i--) s_recent[i] = s_recent[i - 1];
    s_recent[0] = *s;
    s_recent_dirty = true;          /* M6：落盘由 recent_save_tick 去抖处理 */
    xSemaphoreGive(s_lock);
}

/* ============================================================ 队列装载 */

static void queue_store(const sub_song_t *songs, int n, player_src_t src, bool content_changed)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (n > PLAYER_QUEUE_MAX) n = PLAYER_QUEUE_MAX;
    if (n > 0) memcpy(s_queue, songs, (size_t)n * sizeof(sub_song_t));
    s_count = n;
    s_src   = src;
    if (content_changed) s_queue_gen++;
    xSemaphoreGive(s_lock);
    /* 队列换了：把"当前歌在队列里的位置"重新算一遍 */
    if (content_changed) {
        player_status_set_queue(s_index, n, player_mode_name(player_mode()), true);
        /* 「来源」和「模式」都是"设置"，要持久化 —— 不然重启后又回到默认那套。
         * 三个键分开存：src 是 Navidrome 的模式、qmode 是 QQ 的模式、
         * back 是当前用哪个后端（这样两边各自的模式都能记住）。 */
        settings_set_int_lazy("src",   (int)s_src);
        settings_set_int_lazy("qmode", s_qq_mode);
        settings_set_int_lazy("back",  (int)s_back);
    }
}

/* 按来源拉取歌单（会阻塞几百毫秒，只在 player 任务里调） */
static void fill_missing_suffix(sub_song_t *v, int n);   /* 定义在下面，这里先声明 */

/* ★ 开机同步曲库（用户要求做成启动步骤的一步，进度条上能看到）。
 *
 * 为什么需要：**收藏 / 最近播放这两个来源的歌曲是从本地镜像恢复的**，而镜像里的
 * suffix 可能是空的 —— 后缀空 = 判不出格式 = **必然转码**，于是列表里整列歌都变成
 * MP3，而「随机」来源（每次从服务器拉、后缀是全的）却完全正常。开机对一次就干净了。
 *
 * ⚠️ 补后缀要发 HTTP 请求，**绝不能持 s_lock 做**（会挡住 UI 读列表）。
 *    所以先拷出来、放锁、补完再拷回去。 */
void player_sync_library(void)
{
    if (s_lock == NULL) return;
    /* 不在这里判"有没有网" —— player 不该反向依赖 net_mgr（分层约定），
     * 而且没网时下面的取数本来就会快速失败，不影响启动。 */

    /* ① 收藏：整体跟服务器对一次（服务器那边的 suffix 是全的，一次全修好）*/
    starred_ensure(true);

    /* ② 最近播放：服务器没有对应列表，只能逐首补缺的后缀 */
    static sub_song_t *tmp;
    if (tmp == NULL) {
        tmp = heap_caps_malloc(PLAYER_RECENT_MAX * sizeof(sub_song_t), MALLOC_CAP_SPIRAM);
        if (tmp == NULL) return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int n = s_recent_n;
    if (n > 0) memcpy(tmp, s_recent, (size_t)n * sizeof(sub_song_t));
    xSemaphoreGive(s_lock);
    if (n <= 0) return;

    fill_missing_suffix(tmp, n);        /* 里面发 HTTP，所以必须放锁之后 */

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_recent_n == n) memcpy(s_recent, tmp, (size_t)n * sizeof(sub_song_t));
    xSemaphoreGive(s_lock);
    recent_save();                      /* 补好的存回去，下次开机就不用再补 */
}

/* ★ 从本地镜像/落盘列表恢复出来的歌曲，suffix 可能是空的（实测踩过）。
 *
 * 后缀空 = 判不出格式 = **必然转码** → 播「我的收藏」「最近播放」时整列歌都变成 MP3，
 * 而「随机」来源（每次从服务器拉、后缀是全的）却完全正常 —— 症状极迷惑，
 * 当初就是在网页上点歌变 MP3、在屏幕上点同一首却是无损，才顺藤摸到这儿。
 *
 * 这里发现一个补一个：回源拿那一首的完整信息。
 * ⚠️ 限的是**时间**不是条数：一次开机最多花 3 秒补。按条数限的话 50 首要 10 次开机
 *    才补得完，太蠢；按时间限既能一次补完大多数，又不会让开机无限拖下去。
 *    补好的会存回本地，所以第二次开机基本没得补。 */
static void fill_missing_suffix(sub_song_t *v, int n)
{
    int fixed = 0;
    int64_t t0 = esp_timer_get_time() / 1000;
    for (int i = 0; i < n; i++) {
        if ((esp_timer_get_time() / 1000) - t0 > 3000) {
            ESP_LOGW(TAG, "补后缀超 3 秒，剩下的下次开机再补");
            break;
        }
        if (v[i].suffix[0]) continue;
        sub_song_t full;
        if (subsonic_get_song(v[i].id, &full) == ESP_OK && full.suffix[0]) {
            strlcpy(v[i].suffix, full.suffix, sizeof(v[i].suffix));
            v[i].size = full.size;
            fixed++;
        }
    }
    if (fixed) ESP_LOGW(TAG, "列表里有 %d 首缺后缀，已回源补上", fixed);
}

static bool load_source(player_src_t src, bool autoplay, int *first_idx)
{
    static sub_song_t *tmp;       /* 复用，避免每次 malloc */
    if (tmp == NULL) {
        tmp = heap_caps_malloc(PLAYER_QUEUE_MAX * sizeof(sub_song_t), MALLOC_CAP_SPIRAM);
        if (tmp == NULL) {
            ESP_LOGE(TAG, "歌单临时缓冲分配失败（%u KB）",
                     (unsigned)(PLAYER_QUEUE_MAX * sizeof(sub_song_t) / 1024));
            return false;
        }
    }

    int got = 0;
    esp_err_t err;

    /* ---- QQ 音乐后端：6 个模式全由服务端给（收藏/每日30首/百万收藏/新歌推荐/刷歌/雷达）---- */
    if (s_back == PLAYER_BACK_QQ) {
        err = qqmusic_list((qq_mode_t)src, tmp, PLAYER_QUEUE_MAX, &got);
        /* ★ 逐首打后端标记：拼播放地址时要靠它选 URL（见 start_index_from） */
        for (int i = 0; i < got; i++) tmp[i].back = SUB_BACK_QQ;
        if (err == ESP_OK && got > 0) {
            ESP_LOGI(TAG, "QQ「%s」: %d 首", qq_mode_name((qq_mode_t)src), got);
        }
        if (err != ESP_OK || got <= 0) {
            ESP_LOGE(TAG, "QQ「%s」拉取失败（%s，%d 首）—— 保留原队列",
                     qq_mode_name((qq_mode_t)src), esp_err_to_name(err), got);
            return false;
        }
        /* ★ 「收藏」模式里的歌**本来就在「我喜欢」里**，逐首把心形标上 ——
         *   不标的话右上角的收藏标志不会亮（用户报的）。
         *   服务端的歌曲项里**没有 starred 字段**（它按"取某个列表"的语境给数据，
         *   并不知道这首歌在不在你的收藏里），所以在这一层补最省事也最准。
         *   其余模式（每日30首/刷歌…）确实无法确定，保持不亮 —— 那是诚实的。 */
        if ((qq_mode_t)src == QQ_MODE_FAV) {
            for (int i = 0; i < got; i++) tmp[i].starred = true;
        }

        queue_store(tmp, got, s_src, true);      /* 不动 s_src（那是 Navidrome 的模式） */
        *first_idx = 0;
        /* ★ 「收藏」跳过前 N 首（QQ 我喜欢里的置顶歌）。
         *   只改**起播位置**，队列内容和顺序一点不动 ——
         *   置顶那几首还在列表里，用户想听随时能点。 */
        if ((qq_mode_t)src == QQ_MODE_FAV && s_fav_skip > 0 && got > 1) {
            *first_idx = (s_fav_skip < got) ? s_fav_skip : got - 1;
            ESP_LOGW(TAG, "收藏：跳过前 %d 首置顶，从第 %d 首开始",
                     s_fav_skip, *first_idx + 1);
        }
        ESP_LOGW(TAG, "来源切到「QQ 音乐 · %s」（%d 首）%s",
                 qq_mode_name((qq_mode_t)src), got, autoplay ? "" : "（列表页浏览，不打断播放）");
        return true;
    }

    /* ---- Navidrome 后端（原样保留）---- */
    if (src == PLAYER_SRC_RECENT) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        int n = s_recent_n;
        if (n > 0) memcpy(tmp, s_recent, (size_t)n * sizeof(sub_song_t));
        xSemaphoreGive(s_lock);
        got = n;
        err = n > 0 ? ESP_OK : ESP_FAIL;
        fill_missing_suffix(tmp, got);
        /* ⚠️ 这里**不覆盖** back：最近播放可能混着 QQ 歌，覆盖了就会拿错 URL */
        ESP_LOGI(TAG, "来源「最近播放」: %d 首", n);
    } else if (src == PLAYER_SRC_STARRED) {
        /* 切到"我的收藏"= 用户想看最新的，强制跟服务器对一次；
         * 对不上（没网）就用本地镜像 —— M6 之前这里会直接失败，收藏来源变空。 */
        starred_ensure(true);
        bool synced = false;
        got = starred_copy(tmp, PLAYER_QUEUE_MAX, &synced);
        err = got > 0 ? ESP_OK : ESP_FAIL;
        fill_missing_suffix(tmp, got);
        for (int i = 0; i < got; i++) tmp[i].back = SUB_BACK_NAV;
        ESP_LOGI(TAG, "来源「我的收藏」: %d 首%s", got, synced ? "" : "（本地镜像，未与服务器对上）");
    } else {
        err = subsonic_get_random(tmp, 30, &got);
        for (int i = 0; i < got; i++) tmp[i].back = SUB_BACK_NAV;
    }

    if (err != ESP_OK || got <= 0) {
        ESP_LOGE(TAG, "来源「%s」拉取失败（%s，%d 首）—— 保留原队列",
                 player_src_name(src), esp_err_to_name(err), got);
        return false;
    }
    queue_store(tmp, got, src, true);
    *first_idx = 0;
    if (autoplay) {
        ESP_LOGW(TAG, "来源切到「%s」（%d 首）", player_src_name(src), got);
    } else {
        ESP_LOGW(TAG, "来源切到「%s」（%d 首，列表页浏览，不打断当前播放）",
                 player_src_name(src), got);
    }
    return true;
}

/* ============================================================ 起播某一首 */

/* from_ms > 0 = seek：让服务端从这一毫秒开始转码 */
static void start_index_from(int idx, uint32_t from_ms)
{
    int count;
    sub_song_t song;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    count = s_count;
    if (idx < 0 || idx >= count) {
        xSemaphoreGive(s_lock);
        ESP_LOGW(TAG, "起播下标越界: %d（队列 %d 首）", idx, count);
        s_active = false;
        return;
    }
    s_index = idx;
    song = s_queue[idx];
    xSemaphoreGive(s_lock);

    /* 换歌：静音 → 停旧 → 起新 → 解除静音。不加静音会听到断点"咔"一声
     * （旧 PCM 还在 DMA 里，新的一来波形直接跳变）。 */
    board_es8388_mute(true);
    audio_engine_stop();                    /* 内部等 120ms 让三个任务退出 */
    vTaskDelay(pdMS_TO_TICKS(60));           /* 让 DMA 里剩的那点旧音频放完 */

    ae_source_t *old = s_cur_src;
    s_cur_src = NULL;

    char url[768];
    if (song.back == SUB_BACK_QQ) {
        /* ★ QQ 直链**每次播放之前现取** —— vkey 只有 2 小时有效期，
         *   若在装载队列时就把 URL 取好存着，会"存的时候好好的、播的时候 403"。
         *   这里正是"播之前"那一刻。直链约 250~260 字符，url[768] 装得下。
         *
         * ⚠️ QQ **不支持拖进度条**：Subsonic 那边是靠 `timeOffset` 让服务端重转来实现
         *    seek 的，而 QQ 的直链没有这个机制（服务端只给整文件）。
         *   所以这里把 from_ms 归零 —— 从头播，而且位置基准也归零，
         *   不然进度条会显示成一个根本不对的位置。 */
        if (from_ms > 0) {
            ESP_LOGW(TAG, "QQ 音乐不支持拖进度条，从 0:00 重放：「%.24s」", song.title);
            from_ms = 0;
        }
        esp_err_t uerr = qqmusic_stream_url(&song, url, sizeof(url));
        if (uerr != ESP_OK) {
            ESP_LOGE(TAG, "取 QQ 直链失败（%s）：「%.24s」", esp_err_to_name(uerr), song.title);
            restore_mute();
            s_active = false;
            if (old) ae_source_http_free(old);
            return;
        }
        /* ⚠️ 必须标一下：屏幕/网页的"直出/转码"指示器读的是 subsonic_last_raw()，
         *    而那条变量只在 Subsonic 的拼 URL 路径里被写过。QQ 不走那条路，
         *    不标的话指示器永远停在初值 → **一直显示"转码"**（真机踩到过）。 */
        subsonic_note_direct("QQ直连");
    } else {
        uint32_t off_s = from_ms / 1000;
        if (off_s > 0) {
            subsonic_stream_url_at(&song, 0, off_s, url, sizeof(url));
        } else {
            subsonic_stream_url(&song, 0, url, sizeof(url));
        }
    }
    ae_source_t *src = ae_source_http_new(url);
    if (src == NULL) {
        ESP_LOGE(TAG, "创建 HTTP 源失败");
        restore_mute();
        s_active = false;
        if (old) ae_source_http_free(old);
        return;
    }

    /* 先登记到快照（UI/网页立刻看到新歌名），再开流 */
    player_status_set_song(song.id, song.title, song.artist, song.album, song.cover,
                           (uint32_t)((uint64_t)song.duration_s * 1000), song.starred,
                           song.back);
    player_status_set_queue(idx, count, player_mode_name(player_mode()), false);

    s_cur_src = src;
    s_err_streak = 0;
    audio_engine_play(src);                  /* 内部会 stop 掉旧的（已经提前 stop 过了） */
    /* ⚠️ 位置基准要在 play 之后设（play 会把基准清 0），否则 seek 后位置会从 0 重新数 */
    if (from_ms > 0) audio_engine_set_pos_base(from_ms);
    restore_mute();

    if (old) ae_source_http_free(old);        /* 旧源现在才能安全释放 */
    if (from_ms == 0) {
        recent_push(&song);                   /* seek 不算"又听了一遍新歌" */
        resume_reset(song.id);                /* 换歌了：续播位置归零，别把上一首的位置带过来 */
    }

    if (from_ms > 0) {
        ESP_LOGW(TAG, "seek 到 %" PRIu32 "s：[%d/%d] %s - %s",
                 from_ms / 1000, idx + 1, count, song.title, song.artist);
    } else {
        ESP_LOGW(TAG, "▶ [%d/%d] %s - %s (%" PRIu32 "s, %s)%s",
                 idx + 1, count, song.title, song.artist, song.duration_s, song.suffix,
                 song.starred ? " ★" : "");
    }
}

static void start_index(int idx) { start_index_from(idx, 0); }

/* 按歌曲 id 播放：队列里有就跳过去，没有（搜索/收藏里点的）就取回元数据、
 * 追加到队尾再播 —— 这样"下一首"还能继续往下走，队列也自然变成"我播过的" */
static void play_song_id(const char *id)
{
    int count;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    count = s_count;
    for (int i = 0; i < count; i++) {
        if (!strcmp(s_queue[i].id, id)) {
            xSemaphoreGive(s_lock);
            s_active = true;
            start_index(i);
            return;
        }
    }
    xSemaphoreGive(s_lock);

    sub_song_t song;
    if (subsonic_get_song(id, &song) != ESP_OK) {
        ESP_LOGE(TAG, "取不到歌曲 %s（网络？）", id);
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int slot = s_count;
    if (slot < PLAYER_QUEUE_MAX) {
        s_queue[slot] = song;
        s_count++;
        s_queue_gen++;
    } else {
        /* 队列满了：退回"单曲队列"，至少能播出来 */
        s_queue[0] = song;
        s_count = 1;
        slot = 0;
        s_queue_gen++;
    }
    int n = s_count;
    xSemaphoreGive(s_lock);
    player_status_set_queue(slot, n, player_mode_name(player_mode()), true);
    s_active = true;
    start_index(slot);
}

/* 直接给元数据播放（网页把列表里已有的字段带过来了）——省掉一次 getSong 往返 */
static void play_song_meta(const sub_song_t *song)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int count = s_count;
    for (int i = 0; i < count; i++) {
        if (!strcmp(s_queue[i].id, song->id)) {
            xSemaphoreGive(s_lock);
            s_active = true;
            start_index(i);
            return;
        }
    }
    int slot = s_count;
    if (slot < PLAYER_QUEUE_MAX) {
        s_queue[slot] = *song;
        s_count++;
    } else {
        s_queue[0] = *song;      /* 队列满了：退回单曲队列，至少能播 */
        s_count = 1;
        slot = 0;
    }
    s_queue_gen++;
    int n = s_count;
    xSemaphoreGive(s_lock);
    player_status_set_queue(slot, n, player_mode_name(player_mode()), true);
    s_active = true;
    start_index(slot);
}

/* 收藏任意一首（M6：本地先改、再推服务器，推不出去就排队重试）
 *
 * 顺序是刻意的：先改本地镜像 → 界面立刻翻心形，不等网络（Navidrome 的
 * star 请求在这个局域网上要 100~300ms）；服务器那次失败也不再"整件事失败"，
 * 而是进重试队列 —— 以前的实现是"写不进去就什么都不做"，用户在没网时
 * 按收藏会看起来毫无反应。 */
static void star_song_id(const char *id, bool on)
{
    if (id == NULL || id[0] == 0) return;

    /* 1) 先凑出这首歌的元数据：本地镜像要存歌名/封面，否则"我的收藏"里是一条空行 */
    sub_song_t song;
    memset(&song, 0, sizeof(song));
    strlcpy(song.id, id, sizeof(song.id));

    player_status_t st;
    player_status_get(&st);
    bool is_current = (strcmp(st.song_id, id) == 0);
    if (is_current) {
        strlcpy(song.title,  st.title,    sizeof(song.title));
        strlcpy(song.artist, st.artist,   sizeof(song.artist));
        strlcpy(song.album,  st.album,    sizeof(song.album));
        strlcpy(song.cover,  st.cover_id, sizeof(song.cover));
        song.duration_s = st.duration_ms / 1000;
        /* 当前歌的后端标记：状态结构里没有 back，去队列里找同一首。
         * 找不到就按"当前后端"算（多数情况就对：正在放的那首一般来自当前后端）。 */
        song.back = (s_back == PLAYER_BACK_QQ) ? SUB_BACK_QQ : SUB_BACK_NAV;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        for (int i = 0; i < s_count; i++) {
            if (!strcmp(s_queue[i].id, id)) { song.back = s_queue[i].back; break; }
        }
        xSemaphoreGive(s_lock);
    } else {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool found = false;
        for (int i = 0; i < s_count; i++) {                       /* 队列里的那首 */
            if (!strcmp(s_queue[i].id, id)) { song = s_queue[i]; found = true; break; }
        }
        if (!found) {                                            /* 收藏列表里直接取消收藏 */
            for (int i = 0; i < s_starred_n; i++) {
                if (!strcmp(s_starred[i].id, id)) { song = s_starred[i]; found = true; break; }
            }
        }
        xSemaphoreGive(s_lock);
        if (!found) ESP_LOGW(TAG, "收藏的 %s 不在队列/收藏里，只有 id（元数据等刷新时从服务器补）", id);
    }

    /* ============================================================
     * ★ QQ 音乐的歌：走「红心」那一套 —— **能加不能删**
     *
     *  加：真写回 QQ 账号的「我喜欢」（服务端还会回读收藏总数确认）。
     *  删：上游做不到（QQ 对 dirId=201 的删除是静默忽略，详见 qqmusic.h）。
     *      按用户要求**直接报错、什么都不改** —— 本地也不改。
     *      否则界面显示"已取消"、QQ 那边还在，用户回手机 App 一看会以为设备在骗人。
     *
     * ⚠️ 且**绝不碰 s_starred**：那是 Navidrome 收藏的本地镜像。
     *    把 QQ 的歌塞进去，"我的收藏"列表里会混进拼不出 URL 的条目。
     * ============================================================ */
    if (song.back == SUB_BACK_QQ) {
        if (!on) {
            ESP_LOGW(TAG, "QQ 音乐不支持取消红心（上游限制）：「%.32s」"
                          " —— 请到 QQ 音乐 App 里手动取消。**本次未做任何改动**", song.title);
            return;
        }
        bool added = false;
        esp_err_t qerr = qqmusic_favorite(&song, true, &added);
        if (qerr == ESP_OK) {
            ESP_LOGW(TAG, "已加入 QQ「我喜欢」：「%.32s」%s", song.title,
                     added ? "（服务端回读确认已新增）" : "（本来就在收藏里）");
            /* 心形翻过来 —— 但只翻这一首，不动 s_starred */
            player_status_set_starred(true);
            xSemaphoreTake(s_lock, portMAX_DELAY);
            for (int i = 0; i < s_count; i++) {
                if (!strcmp(s_queue[i].id, id)) s_queue[i].starred = true;
            }
            xSemaphoreGive(s_lock);
        } else {
            ESP_LOGE(TAG, "加入 QQ「我喜欢」失败（%s）—— 本地未做任何改动",
                     esp_err_to_name(qerr));
        }
        return;
    }

    /* ---- 以下是 Navidrome 的收藏，原样保留 ---- */

    if (is_current) player_status_set_starred(on);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < s_count; i++) {                       /* 队列那份拷贝的心形也要翻 */
        if (!strcmp(s_queue[i].id, id)) s_queue[i].starred = on;
    }
    xSemaphoreGive(s_lock);

    /* 2) 本地镜像先落实（界面立刻对），3) 再推服务器 */
    starred_local_apply(&song, on);
    starred_save();

    esp_err_t err = subsonic_star(id, on);
    if (err == ESP_OK) {
        ESP_LOGW(TAG, "%s收藏: %s", on ? "已" : "已取消", id);
    } else {
        ESP_LOGW(TAG, "%s收藏没发到服务器（%s），已排队等联网后重试: %s",
                 on ? "已" : "已取消", esp_err_to_name(err), id);
        pend_add(id, on);
        pend_save();
    }
}

/* ============================================================ 队列"加载更多"
 *
 * 背景（用户实测）：QQ「刷歌」上游一次只给 5 首、「雷达」10 首，收藏/歌单也有限。
 * 队列到底之后要么回头重放、要么请服务器再取一批 —— 现在做了后者：
 *   · 播到队列最后一首 → 先取一批（去重追加），有新的就接着放，没有才回头
 *   · 屏幕列表按到底再按"下" → 取一批（异步，不卡界面）
 *   · 网页列表拉到底 → 调 /api/queue/more
 *
 * 只在【本机播放】时有意义：服务器模式下队列是服务器那份，由服务器自己续
 * （server 端 /v1/player/more 已经做了"播到底自动续"）。
 */
static volatile bool s_more_req;      /* 旧的同步标记（保留兼容，不再在 player 任务里取） */
static SemaphoreHandle_t s_more_sem;  /* 给"加载更多"worker 任务打信号 */
static int s_prefetch_idx = -1;       /* 提前预取去重：同一个下标只触发一次 */

int player_queue_more(void)
{
    if (out_remote()) return 0;

    sub_song_t *tmp = heap_caps_malloc(PLAYER_QUEUE_MAX * sizeof(sub_song_t), MALLOC_CAP_SPIRAM);
    if (tmp == NULL) {
        ESP_LOGE(TAG, "加载更多：临时缓冲分配失败");
        return 0;
    }
    int got = 0;
    if (s_back == PLAYER_BACK_QQ) {
        qq_mode_t m = (qq_mode_t)player_mode();
        if (qqmusic_list(m, tmp, PLAYER_QUEUE_MAX, &got) != ESP_OK) got = 0;
        for (int i = 0; i < got; i++) tmp[i].back = SUB_BACK_QQ;
        if (m == QQ_MODE_FAV) {
            for (int i = 0; i < got; i++) tmp[i].starred = true;
        }
    } else if (player_mode() == PLAYER_SRC_RANDOM) {
        /* 只有"随机30首"能再抽一批；最近播放/我的收藏没有下一页 */
        if (subsonic_get_random(tmp, 30, &got) != ESP_OK) got = 0;
        for (int i = 0; i < got; i++) tmp[i].back = SUB_BACK_NAV;
    }

    int added = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < got; i++) {
        bool dup = false;
        for (int j = 0; j < s_count; j++) {
            if (s_queue[j].back == tmp[i].back && strcmp(s_queue[j].id, tmp[i].id) == 0) {
                dup = true;
                break;
            }
        }
        if (dup) continue;
        if (s_count >= PLAYER_QUEUE_MAX) break;
        s_queue[s_count++] = tmp[i];
        added++;
    }
    if (added) s_queue_gen++;
    int n = s_count;
    int idx = s_index;
    xSemaphoreGive(s_lock);

    if (added) player_status_set_queue(idx, n, player_mode_name(player_mode()), false);
    heap_caps_free(tmp);
    ESP_LOGW(TAG, "加载更多：取到 %d 首，新增 %d 首，队列共 %d 首", got, added, n);
    return added;
}

/* ⚠️ 为什么要有独立 worker 任务（实测踩过）：
 *   player_queue_more() 里要发 HTTP + 解析 JSON，**player 任务栈放不下**
 *   （10KB，实测直接 panic 复位 4 次）。所以：
 *     · 需要加载更多时只给 worker 打信号（xSemaphoreGive，立即返回）
 *     · worker 用 8KB 栈，在 player_init 时（内部 RAM 还富余）创建
 *     · player 任务自己**永远不碰网络** */
static void more_worker(void *arg)
{
    for (;;) {
        if (xSemaphoreTake(s_more_sem, portMAX_DELAY) == pdTRUE) {
            player_queue_more();
            vTaskDelay(pdMS_TO_TICKS(200));
        }
    }
}

void player_queue_more_async(void)
{
    if (s_more_sem) {
        xSemaphoreGive(s_more_sem);
    } else {
        s_more_req = true;              /* 极端情况兜底：worker 还没建好 */
    }
}

/* ---------------- 定时关闭（睡眠定时） ----------------
 * 只存一个"到点时间戳"，player 任务里定期比对 —— 这样切歌、切设备、
 * 暂停/继续都不会把定时弄丢（用户要的是"到点暂停"，不是"从开始计时 10 分钟音乐"）。
 * 用 esp_timer 的毫秒，不受系统时间/NTP 影响。 */
static volatile int64_t s_sleep_end_ms;

void player_sleep_set(int minutes)
{
    if (minutes <= 0) {
        s_sleep_end_ms = 0;
        ESP_LOGW(TAG, "定时关闭：已取消");
        return;
    }
    s_sleep_end_ms = (int64_t)(esp_timer_get_time() / 1000) + (int64_t)minutes * 60000;
    ESP_LOGW(TAG, "定时关闭：%d 分钟后暂停播放", minutes);
}

void player_sleep_cancel(void) { s_sleep_end_ms = 0; }

int player_sleep_remaining_s(void)
{
    if (s_sleep_end_ms <= 0) return 0;
    int64_t rem = s_sleep_end_ms - (int64_t)(esp_timer_get_time() / 1000);
    if (rem <= 0) return 0;
    return (int)((rem + 999) / 1000);
}

static void next_or_wrap(int dir)
{
    int count, idx;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    count = s_count;
    idx   = s_index;
    xSemaphoreGive(s_lock);
    if (count <= 0) return;
    if (idx < 0) idx = dir > 0 ? -1 : 0;      /* 不在队列里：从头/尾算起 */
    /* ★ 播到最后一首：不能再同步取（player 任务栈不够，实测 panic），
     *   交给 worker 异步取；本次先回头循环。正常情况下"最后两首时提前预取"
     *   已经把新歌准备好了，走到这里时 count 已经变大，不会真的回头。 */
    if (dir > 0 && idx == count - 1) {
        player_queue_more_async();
    }
    int n = (idx + dir + count) % count;
    start_index(n);
}

/* ============================================================ 音乐来源 */

/* 装载来源队列；取不到就退回随机 30 首（不然设备成哑巴）。成功返回 true */
static bool load_source_chain(player_src_t src, int *first)
{
    if (load_source(src, false, first)) return true;
    /* ★ QQ 那边**不退回别的模式**：用户点的是"每日30首"，悄悄换成"刷歌"只会让人困惑，
     *   而且分不清到底哪一步出了问题。失败就明确失败、保留原队列。
     *   （Navidrome 那边的"退回随机30首"是 M6 之前就有的行为，保持不变。） */
    if (s_back == PLAYER_BACK_QQ) {
        ESP_LOGW(TAG, "QQ 模式「%s」取不到歌（刻意不自动退回别的模式）",
                 qq_mode_name((qq_mode_t)src));
        return false;
    }
    if (src == PLAYER_SRC_RANDOM) return false;
    ESP_LOGW(TAG, "来源「%s」取不到歌，退回随机 30 首", player_src_name(src));
    return load_source(PLAYER_SRC_RANDOM, false, first);
}

static void handle_set_source(int src, bool autoplay)
{
    /* 「模式」的含义**随后端而变**，所以两组下标分别校验：
     *   QQ 音乐   : 0..5  (收藏/每日30首/百万收藏/新歌推荐/刷歌/雷达)
     *   Navidrome : 0..2  (最近播放/我的收藏/随机30首) */
    if (s_back == PLAYER_BACK_QQ) {
        if (src < 0 || src >= QQ_MODE_COUNT) return;
        s_qq_mode = src;
    } else {
        if (src < 0 || src >= PLAYER_SRC_COUNT) return;
        s_src = (player_src_t)src;
    }
    int first = 0;
    if (!load_source_chain((player_src_t)src, &first)) return;
    if (autoplay) {
        s_active = true;
        start_index(first);
    } else {
        /* 列表页浏览：不动播放，但如果当前歌恰好在新队列里，把位置标出来 */
        player_status_set_queue(-1, player_queue_count(), player_mode_name(src), false);
    }
}

/* 换「来源」= 换后端。和换模式走同一条路径（重建队列 → 可选起播）。
 *
 * ★ 每个后端**各自记住**自己上次的模式（s_src / s_qq_mode），所以切过来切回去
 *   不会把模式重置 —— 用户切到 QQ 听两首再切回来，Navidrome 还是原来那个模式。
 *
 * ★ 切换失败必须**回退状态**：否则界面显示"已切到 QQ 音乐"、队列却还是 Navidrome 的，
 *   用户点歌会发现放的是毫不相干的歌。常见失败：Navidrome 没配、QQ 服务连不上。 */
static void handle_set_back(int back, bool autoplay)
{
    if (back < 0 || back >= PLAYER_BACK_COUNT) return;
    player_back_t old = s_back;
    s_back = (player_back_t)back;

    int first = 0;
    if (!load_source_chain((player_src_t)player_mode(), &first)) {
        s_back = old;
        ESP_LOGE(TAG, "切到「%s」失败，保持「%s」（队列没动）",
                 player_back_name((player_back_t)back), player_back_name(old));
        return;
    }
    if (autoplay) {
        s_active = true;
        start_index(first);
    } else {
        player_status_set_queue(-1, player_queue_count(), player_mode_name(player_mode()), false);
    }
    ESP_LOGW(TAG, "来源 = 「%s」，模式「%s」", player_back_name(s_back), player_mode_name(player_mode()));
}

/* 开机：沿用上次来源，并且**接着上次那首、那个位置放**（M6：重启恢复上次曲目与位置）。
 * 上次那首不在恢复出来的队列里（换了来源、收藏被清空）才退回第一首。 */
static void handle_resume(void)
{
    int first = 0;
    /* 沿用上次的「来源 + 模式」—— player_mode() 会按当前后端给出正确下标 */
    if (!load_source_chain((player_src_t)player_mode(), &first)) return;

    uint32_t from = 0;
    int idx = resume_find(player_queue_count(), &from);
    if (idx < 0) idx = first;

    /* ★ 用户要求取消断点续播：一律从 0:00 开始放（队列还是恢复到上次那首，
     *   只是不跳到上次的播放位置）。
     *
     * ⚠️ 这不只是"不要续播"，它还顺带保住了【无损】：续播走的是带 timeOffset
     *    的请求，而 raw 流不吃 timeOffset（实测：同一首 raw 流带不带 timeOffset
     *    拿到的前 8KB 完全一样），所以只要续播就必然落到转码。从 0 开始就不会。
     *
     * （原来的 "resume_on" NVS 开关随菜单里的"开机续播"一起删了。） */
    from = 0;

    s_active = true;
    if (from > 0) {
        start_index_from(idx, from);
        player_status_t st;
        player_status_get(&st);
        ESP_LOGW(TAG, "续播：队列第 %d 首 %s 从 %" PRIu32 "ms 接着放（上次没听完）",
                 idx + 1, st.title, from);
    } else {
        if (idx > 0) ESP_LOGW(TAG, "续播：回到上次那首（队列第 %d 首）", idx + 1);
        start_index(idx);
    }
}

/* ============================================================ M8：搜索 */

/* 真正去搜。只在 player 任务里跑（会阻塞做网络）。 */
static void do_search(const char *q)
{
    if (q == NULL || q[0] == 0) return;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_found_q, q, sizeof(s_found_q));
    s_found_busy = true;
    xSemaphoreGive(s_lock);

    ESP_LOGW(TAG, "搜索 \"%s\"…（%s）", q, player_back_name(s_back));
    int got = 0;
    esp_err_t err;
    /* ★ 搜索也跟着「来源」走 —— 否则切到 QQ 音乐后搜索还在搜 Navidrome，
     *   用户会以为"QQ 里搜不到这首歌"。 */
    if (s_back == PLAYER_BACK_QQ) {
        err = s_found_tmp ? qqmusic_search(q, s_found_tmp, QQ_SONGS_MAX, &got) : ESP_ERR_NO_MEM;
        for (int i = 0; i < got; i++) s_found_tmp[i].back = SUB_BACK_QQ;   /* 逐首打后端标记 */
    } else {
        err = s_found_tmp ? subsonic_search(q, s_found_tmp, SUB_SONGS_MAX, &got) : ESP_ERR_NO_MEM;
        for (int i = 0; i < got; i++) s_found_tmp[i].back = SUB_BACK_NAV;
    }

    /* 搜完了整体换过去（持锁只做 memcpy）*/
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (err == ESP_OK && got > 0) {
        memcpy(s_found, s_found_tmp, (size_t)got * sizeof(sub_song_t));
    }
    s_found_n = (err == ESP_OK) ? got : 0;
    s_found_err = err;
    s_found_busy = false;
    s_found_gen++;
    xSemaphoreGive(s_lock);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "搜索失败: %s", esp_err_to_name(err));
    } else {
        ESP_LOGW(TAG, "搜索 \"%s\"：%d 首%s", q, got, got ? "" : "（没找到）");
    }
}

/* ============================================================ 远程播放（设备=服务器）

 * 用户在菜单里把「设备」切成"服务器"之后，歌由服务器（接了 USB DAC 的那台）
 * 出声，ESP 只当遥控器。这里做三件事：
 *   ① 按播放状态自适应同步服务器状态/队列 —— 于是 UI/网页/按键全都不用改；
 *   ② 把播放类命令转发给服务器；
 *   ③ 切换设备时做"同一首、同一进度"的接管。
 *
 * ⚠️ 这里的 HTTP 都是阻塞的，所以**只在 player 任务里调**（UI 任务调会把界面卡住）。
 */
static uint32_t s_remote_gen = 0;
static int64_t  s_remote_sync_due_ms;

#define REMOTE_SYNC_PLAYING_MS  1000
#define REMOTE_SYNC_PAUSED_MS   3000
#define REMOTE_SYNC_IDLE_MS    10000

static void remote_schedule_next_sync(void)
{
    remote_status_t rs;
    player_remote_status(&rs);
    int64_t delay = REMOTE_SYNC_IDLE_MS;
    if (rs.valid) {
        if (strcmp(rs.state, "playing") == 0)      delay = REMOTE_SYNC_PLAYING_MS;
        else if (strcmp(rs.state, "preparing") == 0) delay = REMOTE_SYNC_PLAYING_MS;
        else if (strcmp(rs.state, "paused") == 0) delay = REMOTE_SYNC_PAUSED_MS;
    }
    s_remote_sync_due_ms = esp_timer_get_time() / 1000 + delay;
}

static bool remote_cmd_done(esp_err_t err)
{
    if (err != ESP_OK) ESP_LOGW(TAG, "远程命令失败: %s", esp_err_to_name(err));
    s_remote_sync_due_ms = 0;       /* 下一轮循环立刻拉状态，别等轮询周期 */
    return true;
}

static void remote_apply_volume(int vol)
{
    if (vol < 0) vol = 0;
    if (vol > 100) vol = 100;
    if (s_volume == vol && s_vol_target == vol && s_vol_remote == vol) return;

    /* 远程模式以服务器音量为权威；屏幕调音量页和网页都读 s_vol_target。 */
    s_volume = s_vol_target = s_vol_remote = vol;
    if (s_out == PLAYER_OUT_BT) {
        s_vol_bt = vol;
        settings_set_int_lazy("vol_bt", s_vol_bt);
    } else {
        s_vol_dac = vol;
        settings_set_int_lazy("vol_dac", s_vol_dac);
    }
}

static void remote_sync(void)
{
    /* 首轮面包屑：万一又在启动时崩，RTC 黑匣子里能看出崩在哪一步 */
    static bool first = true, first_done = true;
    if (first) {
        first = false;
        ESP_LOGW(TAG, "远程同步：首次拉状态开始");
    }
    if (player_remote_fetch() != ESP_OK) {
        /* 连不上：保留上一次画面（比清成 0 好），只把错误记在日志里（限频） */
        static int64_t last_log;
        int64_t now = esp_timer_get_time() / 1000;
        if (now - last_log > 5000) {
            last_log = now;
            ESP_LOGW(TAG, "服务器状态拿不到：%s", player_remote_last_err());
        }
        remote_schedule_next_sync();
        return;
    }
    remote_status_t rs;
    player_remote_status(&rs);
    if (!rs.valid) return;
    if (first_done) {
        first_done = false;
        ESP_LOGW(TAG, "远程同步：首轮成功 state=%s %s / %s，位置 %" PRIu32 "ms",
                 rs.state, rs.title, rs.artist, rs.pos_ms);
    }

    /* 队列：服务器那边 gen 变了才重建本地镜像（队列明细 13KB，别每秒拉） */
    if (rs.gen != s_remote_gen) {
        s_remote_gen = rs.gen;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_count = player_remote_queue_copy(s_queue, PLAYER_QUEUE_MAX);
        s_index = rs.q_index;
        xSemaphoreGive(s_lock);
        player_status_set_queue(rs.q_index, rs.q_count, rs.q_mode, true);
    } else {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_index = rs.q_index;
        xSemaphoreGive(s_lock);
        player_status_set_queue(rs.q_index, rs.q_count, rs.q_mode, false);
    }

    /* 当前歌：变了才动 gen（封面等异步结果靠它避免串台）*/
    player_status_t cur;
    player_status_get(&cur);
    if (rs.id[0] && strcmp(cur.song_id, rs.id) != 0) {
        player_status_set_song(rs.id, rs.title, rs.artist, rs.album, rs.cover,
                               rs.dur_ms, false, (uint8_t)rs.back);
    }
    player_status_set_progress(rs.pos_ms,
                               strcmp(rs.state, "playing") == 0,
                               strcmp(rs.state, "paused") == 0, false);
    player_status_set_preparing(rs.cache_active, rs.cache_pct, rs.cache_state);
    remote_apply_volume(rs.volume);
    player_status_set_volume(rs.volume);
    /* 「来源」的显示跟服务器实际在放的对齐（用户可能在网页上换了来源）*/
    s_back = (rs.back == 1) ? PLAYER_BACK_QQ : PLAYER_BACK_NAV;
    remote_schedule_next_sync();
}

/* 返回 true = 这条命令已经转给服务器，别再走本机逻辑 */
static bool remote_handle_cmd(const player_cmd_t *c)
{
    int back = (s_back == PLAYER_BACK_QQ) ? 1 : 0;
    switch (c->kind) {
        case CMD_NEXT:    return remote_cmd_done(player_remote_next());
        case CMD_PREV:    return remote_cmd_done(player_remote_prev());
        case CMD_TOGGLE: {
            player_status_t st;
            player_status_get(&st);
            if (st.paused)  return remote_cmd_done(player_remote_resume());
            if (st.playing) return remote_cmd_done(player_remote_pause());
            return remote_cmd_done(player_remote_toggle());
        }
        case CMD_RESTART: return remote_cmd_done(player_remote_seek(0));
        case CMD_SEEK:    return remote_cmd_done(player_remote_seek((uint32_t)c->iarg));

        case CMD_PLAY_INDEX: {
            /* 列表页选中的那首：用 id 让服务器放（它自己会插进队列）*/
            sub_song_t s;
            if (player_queue_get(c->iarg, &s)) {
                esp_err_t err = player_remote_play_id(s.back, s.id);
                player_status_set_queue(c->iarg, player_queue_count(), NULL, false);
                remote_cmd_done(err);
            }
            return true;
        }
        case CMD_PLAY_ID: {
            int b = c->meta.id[0] ? (int)c->meta.back : back;
            return remote_cmd_done(player_remote_play_id(
                b, c->meta.id[0] ? c->meta.id : c->sid));
        }
        case CMD_SET_SOURCE: {
            /* 只更新本地"当前模式"（菜单要显示），列表由服务器建 */
            if (s_back == PLAYER_BACK_QQ) {
                if (c->iarg < 0 || c->iarg >= QQ_MODE_COUNT) return true;
                s_qq_mode = c->iarg;
            } else {
                if (c->iarg < 0 || c->iarg >= PLAYER_SRC_COUNT) return true;
                s_src = (player_src_t)c->iarg;
            }
            return remote_cmd_done(player_remote_play_mode(back, c->iarg, 0, 0));
        }
        case CMD_SET_BACK: {
            if (c->iarg < 0 || c->iarg >= PLAYER_BACK_COUNT) return true;
            s_back = (player_back_t)c->iarg;
            /* 两个后端的模式下标含义不同，切过去按"该后端记住的模式" */
            return remote_cmd_done(player_remote_play_mode(c->iarg, player_mode(), 0, 0));
        }
        case CMD_VOLUME: {
            s_volume = c->iarg < 0 ? 0 : (c->iarg > 100 ? 100 : c->iarg);
            esp_err_t err = player_remote_volume(s_mute_target ? 0 : s_volume);
            player_status_set_volume(s_mute_target ? 0 : s_volume);
            s_vol_remote = s_volume;
            if (s_out == PLAYER_OUT_BT) {
                s_vol_bt = s_volume;
                settings_set_int_lazy("vol_bt", s_vol_bt);
            } else {
                s_vol_dac = s_volume;
                settings_set_int_lazy("vol_dac", s_vol_dac);
            }
            ESP_LOGI(TAG, "音量 %d%%（服务器/蓝牙）", s_volume);
            return remote_cmd_done(err);
        }
        case CMD_MUTE: {
            /* 服务器那边没有本机的 DAC 硬静音，只能靠音量 0（够用）*/
            esp_err_t err = player_remote_volume(c->barg ? 0 : s_volume);
            player_status_set_volume(c->barg ? 0 : s_volume);
            return remote_cmd_done(err);
        }
        case CMD_RESUME:
            /* 服务器模式下开机不驱动本机播放（player_resume 那边也会直接跳过）*/
            return true;
        default:
            /* 亮度/收藏/搜索等仍走本机逻辑 */
            return false;
    }
}

/* 切「播放设备」。这是唯一会停下来/接起来的操作，所以单独一个函数。
 *
 * 三条路径：
 *   切回本机          → 停服务器、本机从 0:00 接着放（见下面"保证无损"的说明）
 *   切到服务器        → 本机停、服务器接管（和以前一样）
 *   切到蓝牙音箱      → 先让服务器把音频输出切到蓝牙，再走服务器接管
 *   从蓝牙切到别处    → 先让服务器把音频输出切回 USB DAC（它会主动断开蓝牙）
 *
 * ★ 失败处理：蓝牙那一步失败时**不改 s_out**，相当于自动"留在上一个设备"，
 *   再记一个错误码让 UI toast。绝不能先把 s_out 改了再失败，否则界面显示蓝牙、
 *   实际还在本机出声，用户会以为设备坏了。
 */
static void handle_out_switch(int want)
{
    if (want < 0 || want >= PLAYER_OUT_COUNT) return;
    if (want == s_out) return;
    s_out_err = 0;                       /* 新的一次切换，清掉上次的失败提示 */

    /* ① 离开蓝牙：先让服务器切回 USB DAC。
     *   失败也继续 —— 否则服务器一旦连不上，用户就永远切不回本机了。 */
    if (s_out == PLAYER_OUT_BT) {
        if (player_bt_audio_target(false) != ESP_OK) {
            ESP_LOGE(TAG, "让服务器切回 USB DAC 失败（仍继续切换，本机/服务器各自会再兜底）");
        }
    }

    /* ② 切回本机 */
    if (want == PLAYER_OUT_LOCAL) {
        ESP_LOGW(TAG, "切回「本机」播放");
        remote_status_t rs;
        player_remote_status(&rs);           /* 先把服务器最后的状态记下来 */
        player_remote_stop();                /* 服务器停止出声 */
        player_remote_reset();
        s_out = PLAYER_OUT_LOCAL;
        settings_set_int_lazy("outdev", s_out);
        s_remote_gen = 0;
        /* 恢复"本机"这一路自己的音量（三种输出各自记音量）*/
        s_volume = s_vol_target = s_vol_local;
        board_vol_set(s_volume);
        player_status_set_volume(s_mute_target ? 0 : s_volume);
        ESP_LOGW(TAG, "本机音量恢复到 %d%%", s_volume);

        /* 回到本机：把服务器正在放的那首/那个位置接着放（尽量无缝）*/
        int back = rs.valid ? rs.back : (int)s_back;
        s_back = (back == 1) ? PLAYER_BACK_QQ : PLAYER_BACK_NAV;
        handle_set_back(back, false);        /* 重建本机队列（不自动播）*/
        int idx = 0;
        if (rs.valid && rs.id[0]) {
            int n = player_queue_count();
            for (int i = 0; i < n; i++) {
                sub_song_t s;
                if (player_queue_get(i, &s) && strcmp(s.id, rs.id) == 0) { idx = i; break; }
            }
        }
        if (player_queue_count() > 0) {
            s_active = true;
            /* ★ 保证无损：**不从中间位置接**。
             *   Navidrome 的续播靠 timeOffset，而它一用 timeOffset 就必然转码
             *   （`format=raw` 不支持带偏移）—— 那一首会变成 MP3，用户明确要求避免。
             *   QQ 那边本来就不支持拖进度（见 start_index_from 里的注释）。
             *   所以统一：同一首、从 0:00 重放。 */
            if (rs.valid && rs.pos_ms > 3000) {
                ESP_LOGW(TAG, "切回本机：为保证无损，同一首从 0:00 重放（不接进度 %" PRIu32 "ms）",
                         rs.pos_ms);
            }
            start_index_from(idx, 0);
        }
        return;
    }

    /* ③ 切到蓝牙音箱：先把服务器音频目标切过去（服务器会自动连上次那台）。
     *   必须在动本机之前做 —— 失败就原样返回，用户还在原来的设备上。 */
    if (want == PLAYER_OUT_BT) {
        if (player_bt_audio_target(true) != ESP_OK) {
            ESP_LOGE(TAG, "切到蓝牙音箱失败：服务器拒绝/连不上 → 留在「%s」",
                     player_out_name((player_out_t)s_out));
            s_out_err = PLAYER_OUT_BT;   /* UI 取走后 toast「蓝牙音箱连不上」*/
            return;
        }
    }

    /* ④ 服务器接管（服务器和蓝牙音箱共用这一套）*/
    {
        player_status_t st;
        player_status_get(&st);
        int idx = (s_index >= 0) ? s_index : 0;
        ESP_LOGW(TAG, "切到「%s」播放：%s / %s / 第 %d 首 @%" PRIu32 " ms",
                 player_out_name((player_out_t)want),
                 player_back_name(s_back), player_mode_name(player_mode()),
                 idx + 1, st.position_ms);
        audio_engine_stop();                 /* 本机立刻停止出声 */
        s_active = false;
        s_out = want;
        settings_set_int_lazy("outdev", s_out);
        /* 恢复这个输出自己的音量：本机/DAC/蓝牙各一份（ESP 自己记，不依赖回读）。
         * ★ 不做"切换后回读服务器音量"——切换期间服务器还没切完，回读会取到
         *   上一个设备的音量，实测导致音量在服务器/蓝牙之间串台。 */
        s_volume = s_vol_target = (want == PLAYER_OUT_BT) ? s_vol_bt : s_vol_dac;
        s_vol_remote = s_volume;
        player_remote_volume(s_mute_target ? 0 : s_volume);   /* 推给服务器 */
        player_status_set_volume(s_mute_target ? 0 : s_volume);
        ESP_LOGW(TAG, "「%s」音量恢复到 %d%%", player_out_name((player_out_t)want), s_volume);
        player_remote_reset();
        s_remote_gen = 0;
        int back = (s_back == PLAYER_BACK_QQ) ? 1 : 0;
        /* ★ 2026-11-16 用户反馈："播放中切换播放设备，连歌曲都换了"。
         *   根因：这里用 idx（本机队列下标）让服务器起播，但服务器那边队列的
         *   内容/顺序可能不一样 → 同一个下标指向另一首。
         *   改成优先按**当前这首的 id** 起播；拿不到 id 才退回按 index。 */
        esp_err_t e;
        if (st.song_id[0]) {
            ESP_LOGW(TAG, "切设备：沿用当前这首（id=%s），不按队列下标", st.song_id);
            e = player_remote_play_id(back, st.song_id);
        } else {
            e = player_remote_play_mode(back, player_mode(), idx, 0);
        }
        if (e != ESP_OK) {
            ESP_LOGE(TAG, "让服务器起播失败：%s", esp_err_to_name(e));
        } else {
            /* ⚠️ 随机的模式（刷歌/雷达/随机30首）两边各拉一次结果**必然不同**，
             *    所以起播后对一下：不是同一首就强制让服务器放本机正在放的这首。
             *    这样"切到服务器"听感上是接着放，而不是突然跳到别的歌。 */
            remote_sync();
            remote_status_t now;
            player_remote_status(&now);
            if (st.song_id[0] && strcmp(now.id, st.song_id) != 0) {
                ESP_LOGW(TAG, "服务器队列跟本机不一致（随机模式）→ 强制放同一首 %s",
                         st.song_id);
                player_remote_play_id(back, st.song_id);
            }
            if (st.position_ms > 2000) player_remote_seek(st.position_ms);
        }
        remote_sync();
    }
}

/* ============================================================ 命令分发 */

static void handle_cmd(const player_cmd_t *c)
{
    /* 「播放设备」的切换**两种模式下都要处理**，先单独拿出来 */
    if (c->kind == CMD_OUT) {
        handle_out_switch(c->iarg);
        return;
    }
    /* 设备是"服务器/蓝牙音箱"时：播放类命令转给服务器，亮度/收藏/搜索仍在本机做 */
    if (out_remote() && remote_handle_cmd(c)) return;

    switch (c->kind) {
        case CMD_OUT:
            break;                  /* 上面已处理（这里只为让编译器满意）*/
        case CMD_NEXT:
            s_active = true;
            next_or_wrap(+1);
            break;
        case CMD_PREV:
            s_active = true;
            next_or_wrap(-1);
            break;
        case CMD_TOGGLE: {
            ae_state_t st = audio_engine_state();
            if (audio_engine_is_paused()) {
                audio_engine_pause(false);
                ESP_LOGI(TAG, "继续播放");
            } else if (st == AE_STATE_PLAYING || st == AE_STATE_BUFFERING) {
                audio_engine_pause(true);
                ESP_LOGI(TAG, "暂停");
            } else if (st == AE_STATE_FINISHED || st == AE_STATE_IDLE) {
                s_active = true;
                if (player_queue_count() > 0) start_index(player_queue_index() >= 0
                                                          ? player_queue_index() : 0);
            }
            break;
        }
        case CMD_RESTART:
            s_active = true;
            start_index(player_queue_index() >= 0 ? player_queue_index() : 0);
            break;
        case CMD_PLAY_INDEX:
            s_active = true;
            start_index(c->iarg);
            break;
        case CMD_SET_SOURCE:
            handle_set_source(c->iarg, c->barg);
            break;
        case CMD_SET_BACK:
            handle_set_back(c->iarg, c->barg);
            break;
        case CMD_RESUME:
            handle_resume();
            break;
        case CMD_STAR_REFRESH:
            starred_ensure(c->barg);
            break;
        case CMD_SEARCH:
            do_search(c->query);
            break;
        /* 蓝牙配对页的三条命令：HTTP 都在 player 任务里发（UI 只投命令）*/
        case CMD_BT_SCAN:
            player_bt_task_scan();
            break;
        case CMD_BT_REFRESH:
            player_bt_task_refresh();
            break;
        case CMD_BT_CONNECT:
            player_bt_task_connect(c->bt_addr);
            break;
        case CMD_STAR: {
            player_status_t st;
            player_status_get(&st);
            if (!st.song_id[0]) break;
            star_song_id(st.song_id, c->barg);
            break;
        }
        case CMD_STAR_ID:
            star_song_id(c->sid, c->barg);
            break;
        case CMD_PLAY_ID:
            s_active = true;
            if (c->meta.id[0]) play_song_meta(&c->meta);
            else               play_song_id(c->sid);
            break;
        case CMD_SEEK: {
            int idx = player_queue_index();
            if (idx < 0 || player_queue_count() <= 0) {
                ESP_LOGW(TAG, "不在队列里，无法 seek");
                break;
            }
            /* ⚠️ 转码流没有 Accept-Ranges（实测），seek 只能让服务端从 timeOffset
             *    重转一遍 —— 所以本质是"重新起播 + 位置基准"，约 1 秒缓冲等待。 */
            s_active = true;
            start_index_from(idx, (uint32_t)c->iarg);
            break;
        }

        case CMD_VOLUME:
            s_volume = c->iarg < 0 ? 0 : (c->iarg > 100 ? 100 : c->iarg);
            board_vol_set(s_volume);
            player_status_set_volume(s_mute_target ? 0 : s_volume);
            s_vol_local = s_volume;
            settings_set_int_lazy("vol_local", s_vol_local); /* 去抖落盘：长按连调不会写爆 NVS */
            ESP_LOGI(TAG, "音量 %d%%", s_volume);
            break;

        case CMD_BRIGHT:
            s_bright_target = c->iarg < 5 ? 5 : (c->iarg > 100 ? 100 : c->iarg);
            board_backlight_set(s_bright_target);
            /* 亮度也走去抖（和音量一致）：长按连调时不会把 NVS 写爆。
             * ⚠️ 但本机是**电源开关硬断电**，没有关机流程补写 —— 去抖窗口内关机
             *    会丢。补偿办法在 UI 侧：**离开亮度页时立刻补一次落盘**
             *    （见 ui_pages.c 的 ui_vol_commit，由 ui_keys.c 的 k4_navigate 调用）。*/
            settings_set_int_lazy("bright", s_bright_target);
            ESP_LOGI(TAG, "亮度 %d%%", s_bright_target);
            break;

        case CMD_MUTE:
            /* ★ 必须用 ES8388 的 DAC 硬静音，不能只把音量设成 0：
             *   音量 0 = 模拟 -45dB + 数字 -15dB，用户反馈"不是真静音"（还有声音）。 */
            board_es8388_set_mute(c->barg);
            player_status_set_volume(c->barg ? 0 : s_volume);
            break;
    }
}

static void player_task(void *arg)
{
    ESP_LOGI(TAG, "player 任务启动（core %d, prio %d）", PLAYER_TASK_CORE, PLAYER_TASK_PRIO);
    for (;;) {
        player_cmd_t c;
        if (xQueueReceive(s_q, &c, pdMS_TO_TICKS(200)) == pdTRUE) {
            handle_cmd(&c);
            continue;                       /* 有命令就连续处理，别漏 */
        }
        /* 周期活儿都放这里：命令队列空的时候每 200ms 走一遍。
         * 它们各自判断"到点没" —— 队列忙的时候不做也安全（去抖只是延后）。 */
        settings_tick();                    /* 把所有去抖中的设置项落盘（音量/来源…） */
        recent_save_tick();                 /* M6：最近播放落盘（变了 10 秒后写一次） */
        starred_save_tick();                /* M6：收藏镜像落盘 */
        pend_retry_tick();                  /* M6：离线攒下的收藏操作，每分钟补发一次 */

        /* ★ 定时关闭：到点就暂停。
         *   ⚠️ 必须放在下面 `if (out_remote()) … continue;` **之前** ——
         *   远程模式（服务器/蓝牙音箱）会 continue 跳过后面的周期活儿，
         *   放后面就永远不执行（实测就是这么"到点不暂停"的）。 */
        if (s_sleep_end_ms > 0 &&
            (int64_t)(esp_timer_get_time() / 1000) >= s_sleep_end_ms) {
            s_sleep_end_ms = 0;
            player_status_t sst;
            player_status_get(&sst);
            if (sst.playing && !sst.paused) player_toggle();
            ESP_LOGW(TAG, "定时关闭：时间到 → 已暂停播放");
        }

        /* ★ 设备=服务器/蓝牙音箱：本机不出声。按状态自适应拉服务器状态，
         *   播放 1s / 暂停 3s / 停止或离线 10s；远程命令后立即补拉。
         *   其余周期活儿（落盘/补发收藏）照常，然后**跳过本机引擎逻辑** ——
         *   否则会去读一个已经停掉的 audio_engine 状态，凭空"下一首"。 */
        if (out_remote()) {
            int64_t now = esp_timer_get_time() / 1000;
            if (s_remote_sync_due_ms == 0 || now >= s_remote_sync_due_ms) remote_sync();
            continue;
        }

        resume_tick();                      /* M6：每 20 秒记一次续播位置 */
        /* ★ 快播到队列末尾（最后两首之内）就**提前**让 worker 取下一批：
         *   这样播到最后一首时队列已经变长，next_or_wrap 不会回头重放。
         *   ⚠️ 这里只打信号，取数在 worker 任务里做（player 任务栈不够跑 HTTP）。 */
        if (s_active && s_count > 0 && s_index >= s_count - 2 && s_prefetch_idx != s_index) {
            s_prefetch_idx = s_index;
            ESP_LOGW(TAG, "快到队列末尾（%d/%d）→ 提前加载更多", s_index + 1, s_count);
            player_queue_more_async();
        }
        if (s_more_req) {                 /* worker 还没建好时的兜底：清掉标记，不在这里取 */
            s_more_req = false;
        }
        if (!s_active) continue;

        /* 无命令时：看引擎状态决定要不要自动接下一首 */
        ae_state_t st = audio_engine_state();
        if (st == AE_STATE_FINISHED) {
            /* ⚠️⚠️ 这里必须区分【真播完】和【流被掐断】—— 用户报的"偶发卡顿"就是这个。
             *
             * 引擎在"网络读取出错"时也会置 s_fetch_eof（见 audio_engine.c 的 fetch 任务），
             * 于是它走的是**"播放结束"**这条路（AE_STATE_FINISHED），**不是 ERROR** ——
             * 所以上面那个 ERROR 分支根本轮不到。原来的代码一看到 FINISHED 就"下一首"，
             * 用户听到的就是"歌放一半突然跳走"。
             *
             * 实测（2026-09-25 抓了 6 分钟）：网络取流 23KB/s == 解码消耗 23KB/s、
             * ring_in/ring_pcm 一直是满的 —— **缓冲和服务器都不是瓶颈**；真正发生的是
             * 大约每 5 分钟连接被对方关掉一次（`读取错误 (-1)` → `tcp_read error`）。
             * 所以正确反应是"从声音停住的位置接着放"（位置由 DMA 帧数推导，可信；
             * Navidrome 对转码流支持 timeOffset），代价只有约 1 秒重连。
             * ⚠️ 位置要在 start_index_* 之前读：那里面会 audio_engine_stop() 清掉基准。 */
            if (audio_engine_is_error()) {
                uint32_t pos = audio_engine_position_ms();
                player_status_t pst;
                player_status_get(&pst);
                uint32_t dur = pst.duration_ms;
                /* ⚠️ 还要再分一种情况：**歌本来就放完了**。
                 * Navidrome 的转码流在收尾时连接是【被复位】的（不是正常关闭），
                 * 所以每首歌结束时读出来也是"错误"而不是 EOF —— 实测到
                 * "位置 133953 / 总长 134000" 还判成断流，于是在歌尾反复续播、
                 * 永远进不了下一首（死循环）。离结尾 3 秒以内就当它唱完了。 */
                bool at_end = (dur > 0 && (uint64_t)pos + 3000 >= (uint64_t)dur);
                if (at_end) {
                    ESP_LOGI(TAG, "本首播完（%" PRIu32 "/%" PRIu32 " ms，连接被复位）→ 下一首",
                             pos, dur);
                    next_or_wrap(+1);
                } else if (pos > 3000) {
                    ESP_LOGW(TAG, "流被掐断在 %" PRIu32 " ms（总长 %" PRIu32 "）→ 从这儿接着放",
                             pos, dur);
                    start_index_from(s_index, pos);
                } else {
                    ESP_LOGW(TAG, "流刚起就断了（%" PRIu32 " ms）→ 换下一首", pos);
                    next_or_wrap(+1);
                }
            } else {
                ESP_LOGI(TAG, "本首播完 → 下一首");
                next_or_wrap(+1);
            }
        } else if (st == AE_STATE_ERROR) {
            /* ★★ 断流/出错：**从当前位置接着放，不要从头重放**。
             *
             * 为什么这么改：实测（2026-09-25 抓的 5 分钟数据）——
             *   网络取流 23KB/s == 解码消耗 23KB/s，ring_in/ring_pcm 一直是满的，
             *   **缓冲和服务器都不是瓶颈**；真正发生的是大约每 5 分钟连接被对方关掉一次
             *   （`http_src: 读取错误 (-1)` → `transport_base: tcp_read error`）。
             *   而原来的处理是"重试当前这首" = `start_index()` = **从头重放**，
             *   用户听到的就是"歌突然跳回开头"（他报的"偶发卡顿"）。
             *
             * 我们的位置本来就可信（由 DMA 帧数推导），Navidrome 也支持 timeOffset
             * 从任意位置重转 —— 所以直接续上，代价只有约 1 秒的重连。
             * ⚠️ 位置必须在 start_index_* 之前读：那里面会 audio_engine_stop() 把基准清掉。 */
            uint32_t pos = audio_engine_position_ms();
            if (++s_err_streak <= 2) {
                if (pos > 3000) {
                    ESP_LOGW(TAG, "播放出错（第 %d 次）→ 从 %" PRIu32 " ms 接着放（断流，不重头）",
                             s_err_streak, pos);
                    start_index_from(s_index, pos);
                } else {
                    ESP_LOGW(TAG, "播放出错（第 %d 次）→ 重试当前这首（刚开始，从头放）",
                             s_err_streak);
                    start_index(s_index);
                }
            } else if (s_err_streak <= 6) {
                ESP_LOGW(TAG, "连续出错 → 跳过这一首");
                next_or_wrap(+1);
            } else {
                ESP_LOGE(TAG, "连续 %d 次出错，停止自动连播（检查网络/Navidrome）", s_err_streak);
                s_active = false;
                audio_engine_stop();
            }
        }
    }
}

/* ============================================================ 公开接口 */

esp_err_t player_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) return ESP_FAIL;
    /* ★ 命令队列放 PSRAM（2026-11-15 实测踩到的坑）：
     *   8 条 × player_cmd_t（含 sub_song_t 元数据）约 3KB 内部 SRAM。
     *   给 player_cmd_t 加蓝牙连接命令后，开机内部 SRAM 掉到 19KB，
     *   网页控制台的 httpd 任务（8KB 栈）直接 ESP_ERR_HTTPD_TASK 起不来 ——
     *   设备能放歌能 ping，但网页/OTA 全没了。
     *   队列只在任务之间收发、从不在中断里用，放 PSRAM 安全；
     *   而且 flash 写（OTA）期间别的任务本来就被停住，不会在 cache 关掉时碰它。 */
    s_q = xQueueCreateWithCaps(8, sizeof(player_cmd_t), MALLOC_CAP_SPIRAM);
    if (s_q == NULL) return ESP_FAIL;

    /* 大队列全进 PSRAM（内部 SRAM 只留给协议栈/任务栈/DMA） */
    s_queue = heap_caps_calloc(PLAYER_QUEUE_MAX, sizeof(sub_song_t), MALLOC_CAP_SPIRAM);
    s_recent = heap_caps_calloc(PLAYER_RECENT_MAX, sizeof(sub_song_t), MALLOC_CAP_SPIRAM);
    if (s_queue == NULL || s_recent == NULL) {
        ESP_LOGE(TAG, "队列分配失败（队列 %u KB + 最近 %u KB）",
                 (unsigned)(PLAYER_QUEUE_MAX * sizeof(sub_song_t) / 1024),
                 (unsigned)(PLAYER_RECENT_MAX * sizeof(sub_song_t) / 1024));
        return ESP_ERR_NO_MEM;
    }

    /* M6 的落盘用缓冲。分配失败不致命（缓存功能降级，播放照常），所以只告警。 */
    s_starred = heap_caps_calloc(PLAYER_STAR_MAX, sizeof(sub_song_t), MALLOC_CAP_SPIRAM);
    s_pend    = heap_caps_calloc(PLAYER_STAR_PEND_MAX, sizeof(star_op_t), MALLOC_CAP_SPIRAM);
    s_snap    = heap_caps_malloc(PLAYER_STAR_MAX * sizeof(sub_song_t), MALLOC_CAP_SPIRAM);
    s_json    = heap_caps_malloc(JSON_BUF, MALLOC_CAP_SPIRAM);
    /* M8 搜索：两块结果缓冲（一块给网络直接写、一块给 UI 读，避免持锁做网络）*/
    s_found     = heap_caps_calloc(SUB_SONGS_MAX, sizeof(sub_song_t), MALLOC_CAP_SPIRAM);
    s_found_tmp = heap_caps_calloc(SUB_SONGS_MAX, sizeof(sub_song_t), MALLOC_CAP_SPIRAM);
    if (s_found == NULL || s_found_tmp == NULL) {
        ESP_LOGE(TAG, "搜索结果缓冲分配失败（搜不了，其它功能正常）");
    }
    if (s_starred == NULL || s_pend == NULL || s_snap == NULL || s_json == NULL) {
        ESP_LOGE(TAG, "落盘缓冲分配失败 —— 最近播放/收藏不会持久化（PSRAM 不够？）");
        /* 半套一起清掉，后面所有落盘入口只判断 s_persist_ok 一个标志 */
        heap_caps_free(s_starred); s_starred = NULL;
        heap_caps_free(s_pend);    s_pend = NULL;
        heap_caps_free(s_snap);    s_snap = NULL;
        heap_caps_free(s_json);    s_json = NULL;
    } else {
        s_persist_ok = true;
    }

    /* 音量与来源：NVS 里存的上次设置优先，没有才用默认值 */
    s_vol_local = settings_get_int("vol_local", 40);
    s_vol_dac   = settings_get_int("vol_dac", 30);
    s_vol_bt    = settings_get_int("vol_bt", 20);
    if (s_vol_local < 0 || s_vol_local > 100) s_vol_local = 40;
    if (s_vol_dac   < 0 || s_vol_dac   > 100) s_vol_dac   = 30;
    if (s_vol_bt    < 0 || s_vol_bt    > 100) s_vol_bt    = 20;
    s_vol_remote = s_vol_dac;
    s_volume = s_vol_target = s_vol_local;
    board_vol_set(s_volume);

    /* 亮度也恢复（背光要等 ui_start 里 board_backlight_init 之后才能真正设，
     * 这里只把值读出来，ui_pages_apply_brightness() 负责施加） */
    s_bright_target = settings_get_int("bright", 100);
    if (s_bright_target < 5 || s_bright_target > 100) s_bright_target = 100;
    /* 播放设备：0=本机（默认）/ 1=服务器 */
    s_out = settings_get_int("outdev", PLAYER_OUT_LOCAL);
    if (s_out < 0 || s_out >= PLAYER_OUT_COUNT) s_out = PLAYER_OUT_LOCAL;

    /* 「来源」（后端）和每个后端各自的「模式」—— 三个键都恢复 */
    int src = settings_get_int("src", (int)PLAYER_SRC_RANDOM);
    if (src >= 0 && src < PLAYER_SRC_COUNT) s_src = (player_src_t)src;
    int bk = settings_get_int("back", (int)PLAYER_BACK_NAV);
    if (bk >= 0 && bk < PLAYER_BACK_COUNT) s_back = (player_back_t)bk;
    int qm = settings_get_int("qmode", (int)QQ_MODE_FAV);
    if (qm >= 0 && qm < QQ_MODE_COUNT) s_qq_mode = qm;
    /* 「收藏」跳过前 N 首置顶（0 = 不跳） */
    int fs = settings_get_int("favskip", 5);
    if (fs >= 0 && fs <= 50) s_fav_skip = fs;

    /* ---- M6：从 cache 分区恢复。store 没挂上就跳过，一切照旧（只是重启后为空）---- */
    if (store_ready() && s_persist_ok) {
        int n = list_load(F_RECENT, s_recent, PLAYER_RECENT_MAX);
        if (n > 0) { s_recent_n = n; s_recent_loaded = true; }
        n = list_load(F_STAR, s_starred, PLAYER_STAR_MAX);
        if (n > 0) { s_starred_n = n; s_starred_gen++; }
        pend_load();
        ESP_LOGW(TAG, "cache 恢复到内存：最近播放 %d 条%s / 收藏 %d 首 / 待重试收藏 %d 条",
                 s_recent_n, s_recent_loaded ? "" : "（全新）", s_starred_n, s_pend_n);
    } else {
        ESP_LOGW(TAG, "cache 分区没挂上：最近播放/收藏只存在内存里（重启会丢）");
    }

    player_status_set_volume(s_volume);
    player_status_set_queue(-1, 0, player_mode_name(player_mode()), true);

    /* ★ 2026-11-16 用户反馈："刚启动时播放页没标题、没封面，但歌其实在放"。
     *   原因是远程模式（服务器/蓝牙）要等服务器第一次状态回来才填歌名/封面，
     *   实测首次同步可能失败重试，最多要等十几二十秒，这期间播放页是空白的。
     *   这里先用本地 cache 里的"最近播放第 0 条"做占位，界面立刻有内容；
     *   服务器状态一到（remote_status 里 set_song）就会覆盖成真实信息。 */
    if (out_remote() && s_recent_n > 0 && s_recent[0].title[0]) {
        const sub_song_t *r = &s_recent[0];
        player_status_set_song(r->id, r->title, r->artist, r->album, r->cover,
                               r->duration_s * 1000U, r->starred, r->back);
        ESP_LOGW(TAG, "开机占位显示上次那首：「%.32s」（等服务器状态回来再更正）", r->title);
    }

    /* 远程播放器（设备=服务器/蓝牙音箱时用）：只建锁和 PSRAM 队列，不联网 */
    player_remote_init();
    player_bt_init();          /* 蓝牙列表：PSRAM 快照，同样不联网 */
    if (out_remote()) {
        ESP_LOGW(TAG, "播放设备=%s（NVS 恢复）：本机不出声，状态从 %s 镜像",
                 player_out_name((player_out_t)s_out), qqmusic_host());
    }

    xTaskCreatePinnedToCore(player_task, "player", PLAYER_TASK_STACK, NULL,
                            PLAYER_TASK_PRIO, NULL, PLAYER_TASK_CORE);

    /* "加载更多"的 worker：单独 8KB 栈（HTTP + JSON 解析要这么多）。
     * ⚠️ 必须在 player 任务里**永远不碰网络**：实测把 qqmusic_list 放进
     *    player 任务会栈溢出 → panic 复位（连续 4 次）。这里用独立任务隔离。 */
    s_more_sem = xSemaphoreCreateBinary();
    if (s_more_sem != NULL) {
        if (xTaskCreate(more_worker, "qmore", 8192, NULL, 3, NULL) != pdPASS) {
            ESP_LOGE(TAG, "加载更多 worker 创建失败（列表到底将无法续取）");
        } else {
            ESP_LOGI(TAG, "加载更多 worker 已就绪（8KB 栈）");
        }
    }
    ESP_LOGI(TAG, "就绪：队列 %d 首 / 最近 %d 条（都在 PSRAM），音量 %d%%，上次来源「%s · %s」",
             PLAYER_QUEUE_MAX, PLAYER_RECENT_MAX, s_volume,
             player_back_name(s_back), player_mode_name(player_mode()));
    return ESP_OK;
}

static void post(cmd_kind_t kind, int iarg, bool barg)
{
    if (s_q == NULL) return;
    player_cmd_t c = { .kind = kind, .iarg = iarg, .barg = barg, .iarg2 = 0 };
    /* 满了就丢最旧的命令：宁可少一次按键，也不能阻塞按键任务 */
    if (xQueueSend(s_q, &c, 0) != pdTRUE) ESP_LOGW(TAG, "命令队列满，丢弃 %d", (int)kind);
}

void player_set_source(player_src_t src, bool autoplay) { post(CMD_SET_SOURCE, (int)src, autoplay); }

/* 换「模式」：含义随后端变（QQ 6 个 / Navidrome 3 个），所以这里**不做校验**，
 * 统一交给 player 任务里的 handle_set_source 按当前后端校验。
 * 校验放在任务里也是必须的：s_back 只在任务上下文里改，UI 那边读到的可能是旧值。 */
void player_set_mode(int i, bool autoplay) { post(CMD_SET_SOURCE, i, autoplay); }

void player_set_source_next(int dir, bool autoplay)
{
    int n = player_mode_count();
    if (n <= 0) return;
    int next = (player_mode() + (dir >= 0 ? 1 : n - 1)) % n;
    post(CMD_SET_SOURCE, next, autoplay);
}

void player_set_back(player_back_t b, bool autoplay) { post(CMD_SET_BACK, (int)b, autoplay); }

player_back_t player_back(void) { return s_back; }

int  player_fav_skip(void) { return s_fav_skip; }
void player_set_fav_skip(int n)
{
    if (n < 0) n = 0;
    if (n > 50) n = 50;
    s_fav_skip = n;
    settings_set_int("favskip", n);      /* 立刻落盘（这种改动很稀疏，不用去抖） */
    ESP_LOGW(TAG, "「收藏」跳过前 %d 首（下次进收藏生效）", n);
}

const char *player_back_name(player_back_t b)
{
    switch (b) {
        case PLAYER_BACK_QQ:  return "QQ音乐";
        case PLAYER_BACK_NAV: return "Navidrome";
        default:              return "";
    }
}

int player_mode(void)
{
    return (s_back == PLAYER_BACK_QQ) ? s_qq_mode : (int)s_src;
}

int player_mode_count(void)
{
    return (s_back == PLAYER_BACK_QQ) ? QQ_MODE_COUNT : PLAYER_SRC_COUNT;
}

const char *player_mode_name(int i)
{
    if (s_back == PLAYER_BACK_QQ) {
        return (i >= 0 && i < QQ_MODE_COUNT) ? qq_mode_name((qq_mode_t)i) : "";
    }
    return (i >= 0 && i < PLAYER_SRC_COUNT) ? player_src_name((player_src_t)i) : "";
}

void player_play_index(int idx) { post(CMD_PLAY_INDEX, idx, false); }
void player_next(void)          { post(CMD_NEXT, 0, false); }
void player_prev(void)          { post(CMD_PREV, 0, false); }
void player_toggle(void)        { post(CMD_TOGGLE, 0, false); }
void player_restart(void)       { post(CMD_RESTART, 0, false); }
void player_star(bool on)       { post(CMD_STAR, 0, on); }

void player_star_song(const char *song_id, bool on)
{
    if (song_id == NULL || song_id[0] == 0) return;
    player_cmd_t c = { .kind = CMD_STAR_ID, .barg = on };
    strlcpy(c.sid, song_id, sizeof(c.sid));
    if (s_q == NULL || xQueueSend(s_q, &c, 0) != pdTRUE) ESP_LOGW(TAG, "命令队列满，丢弃收藏");
}

void player_play_song_id(const char *song_id)
{
    if (song_id == NULL || song_id[0] == 0) return;
    player_cmd_t c = { .kind = CMD_PLAY_ID };
    strlcpy(c.sid, song_id, sizeof(c.sid));
    if (s_q == NULL || xQueueSend(s_q, &c, 0) != pdTRUE) ESP_LOGW(TAG, "命令队列满，丢弃播放");
}

void player_play_song(const sub_song_t *song)
{
    if (song == NULL || song->id[0] == 0) return;
    /* ⚠️ player_cmd_t 现在有 ~380 字节（含 sub_song_t），队列深度 8 → 3KB 命令队列。
     * 按值传进队列没有额外的拷贝成本（xQueueSend 本来就要拷结构体），
     * 但**不能用 xQueueSendFromISR 之外的方式发大结构**——这里都是任务上下文，没问题。 */
    player_cmd_t c = { .kind = CMD_PLAY_ID };
    c.meta = *song;
    strlcpy(c.sid, song->id, sizeof(c.sid));
    if (s_q == NULL || xQueueSend(s_q, &c, 0) != pdTRUE) ESP_LOGW(TAG, "命令队列满，丢弃播放");
}

void player_seek(uint32_t pos_ms) { post(CMD_SEEK, (int)pos_ms, false); }

void player_search(const char *query)
{
    if (query == NULL || query[0] == 0) return;
    /* 和 player_star_song 一样手动组包：post() 只带 iarg/barg，装不下字符串 */
    player_cmd_t c = { .kind = CMD_SEARCH };
    strlcpy(c.query, query, sizeof(c.query));
    if (s_q == NULL || xQueueSend(s_q, &c, 0) != pdTRUE) ESP_LOGW(TAG, "命令队列满，丢弃搜索");
}

int player_search_count(void)
{
    if (s_lock == NULL) return 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int n = s_found_n;
    xSemaphoreGive(s_lock);
    return n;
}

bool player_search_get(int idx, sub_song_t *out)
{
    if (s_lock == NULL || out == NULL) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool ok = (idx >= 0 && idx < s_found_n);
    if (ok) *out = s_found[idx];
    xSemaphoreGive(s_lock);
    return ok;
}

uint32_t player_search_gen(void)   { return s_found_gen; }
bool     player_search_busy(void)  { return s_found_busy; }
esp_err_t player_search_err(void)  { return s_found_err; }
const char *player_search_query(void) { return s_found_q; }

void player_volume(int vol)
{
    if (vol < 0) vol = 0;
    if (vol > 100) vol = 100;
    s_vol_target = vol;                /* 先更新请求值：界面读的是它，不会慢一拍 */
    post(CMD_VOLUME, vol, false);
}

void player_set_mute(bool on) { s_mute_target = on; post(CMD_MUTE, 0, on); }

void player_set_brightness(int pct)
{
    if (pct < 5) pct = 5;
    if (pct > 100) pct = 100;
    s_bright_target = pct;
    post(CMD_BRIGHT, pct, false);
}

/* ---------------- 播放设备（本机 / 服务器 / 蓝牙音箱） ----------------
 * 这里是"改状态 + 投命令"，真正的切换在 player 任务里做（见 handle_out_switch）：
 * 停本机出声、让服务器接管 —— 这些会阻塞（HTTP），绝不能在调用方（UI 任务）里做。 */
void player_set_out(player_out_t o)
{
    if (o < 0 || o >= PLAYER_OUT_COUNT) return;
    if (s_out == (int)o) return;
    /* ⚠️ 这里**只投命令，不要先改 s_out** —— 真正的切换（停本机/让服务器接管）
     *    在 player 任务里做（要发 HTTP，不能阻塞 UI）。以前这里先把 s_out 改了，
     *    结果 handle_out_switch 一进去发现"已经等于目标"就直接返回，切换动作从来没执行过
     *    （症状：s_out 变了、命令走了远程，但本机没停、服务器也没开始放）。 */
    post(CMD_OUT, (int)o, false);
}

player_out_t player_out(void) { return (player_out_t)s_out; }

int player_out_take_error(void)
{
    int v = s_out_err;
    s_out_err = 0;
    return v;
}

const char *player_out_name(player_out_t o)
{
    switch (o) {
        case PLAYER_OUT_LOCAL:  return "本机";
        case PLAYER_OUT_SERVER: return "服务器";
        case PLAYER_OUT_BT:     return "蓝牙音箱";
        default:                return "?";
    }
}

/* ---------------- 蓝牙音箱配对（对外只投命令，HTTP 在 player 任务里） ----------------
 * 接口与 remote 队列同一套思路：UI 任务栈小，直接发 HTTP 会崩，所以这里只 post。 */
void player_bt_scan(void)    { post(CMD_BT_SCAN, 0, false); }
void player_bt_refresh(void) { post(CMD_BT_REFRESH, 0, false); }

void player_bt_connect(const char *addr)
{
    if (addr == NULL || addr[0] == 0) return;
    if (s_q == NULL) return;
    player_cmd_t c = { .kind = CMD_BT_CONNECT };
    strlcpy(c.bt_addr, addr, sizeof(c.bt_addr));
    if (xQueueSend(s_q, &c, 0) != pdTRUE) ESP_LOGW(TAG, "命令队列满，丢弃蓝牙连接");
}

int player_queue_count(void)
{
    if (s_lock == NULL) return 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int n = s_count;
    xSemaphoreGive(s_lock);
    return n;
}

int player_queue_index(void)
{
    if (s_lock == NULL) return -1;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int i = s_index;
    xSemaphoreGive(s_lock);
    return i;
}

int player_recent_count(void)
{
    if (s_lock == NULL) return 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int n = s_recent_n;
    xSemaphoreGive(s_lock);
    return n;
}

bool player_recent_get(int idx, sub_song_t *out)
{
    if (s_lock == NULL) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool ok = (idx >= 0 && idx < s_recent_n);
    if (ok) *out = s_recent[idx];
    xSemaphoreGive(s_lock);
    return ok;
}

bool player_queue_get(int idx, sub_song_t *out)
{
    if (s_lock == NULL) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool ok = (idx >= 0 && idx < s_count);
    if (ok) *out = s_queue[idx];
    xSemaphoreGive(s_lock);
    return ok;
}

uint32_t player_queue_gen(void)
{
    if (s_lock == NULL) return 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t g = s_queue_gen;
    xSemaphoreGive(s_lock);
    return g;
}

player_src_t player_source(void) { return s_src; }
/* 返回"请求值"而不是"已写入 ES8388 的值" —— 界面要立刻反映按键，不能慢一拍 */
int  player_volume_get(void) { return s_vol_target; }
int  player_brightness(void) { return s_bright_target; }
bool player_is_muted(void)   { return s_mute_target; }

/* ============================================================ M6：续播 / 收藏镜像 */

void player_resume(void)
{
    /* 设备=服务器/蓝牙音箱时开机**不要**驱动本机播放：本机不出声，状态由 remote_sync 镜像 */
    if (out_remote()) {
        ESP_LOGW(TAG, "开机续播跳过：播放设备=%s，本机不出声",
                 player_out_name((player_out_t)s_out));
        return;
    }
    post(CMD_RESUME, 0, false);
}

void player_starred_refresh(bool force) { post(CMD_STAR_REFRESH, 0, force); }

int player_starred_list(sub_song_t *out, int max, bool *synced)
{
    return starred_copy(out, max, synced);
}

uint32_t player_starred_gen(void) { return s_starred_gen; }

int player_starred_pending(void)
{
    if (s_lock == NULL) return 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int n = s_pend_n;
    xSemaphoreGive(s_lock);
    return n;
}

int64_t player_starred_age_ms(void)
{
    if (s_starred_ok_ms < 0) return -1;      /* 本次开机还没成功对上过 */
    return esp_timer_get_time() / 1000 - s_starred_ok_ms;
}
