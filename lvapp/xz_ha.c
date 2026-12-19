/* xz_ha.c - Home Assistant 数据层：按设备组织、后台线程轮询、控制命令队列。
   不依赖 LVGL，也不碰界面；网络请求都在后台线程里做，不会卡住动画。
 *
 * 数据来源是 HA 的模板接口（/api/template，模板见 ha_tmpl.h）：一次返回我们关心的
   实体，每个带 状态 / 所属设备 id / 设备名 / 显示名 / 属性。米家接入后整份 /api/states
   超过 100KB，而且实体里一大半是设备的附属功能，所以不再直接解析它，而是按设备归组。 */
#include "xz_ha.h"
#include "ha_tmpl.h"

#include <arpa/inet.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

/* Home Assistant 的地址和访问令牌写在自己的 ha_config.h 里（这个文件不随代码发布），
   模板见 ha_config.example.h。 */
#include "ha_config.h"

#define HA_POLL_SEC 5      /* 平时多少秒轮询一次 */
#define HA_FAST_SEC  1     /* 刚操作过设备后，几秒内改为 1 秒一刷 */
#define HA_FAST_LAST 3
#define RESP_CAP (160 * 1024)
#define FLAT_MAX 200       /* 一次最多接收多少个实体 */

/* ---------- 命令队列 ---------- */
typedef struct {
    char path[96];
    char body[320];
    int local;             /* 1: 发给设备本机 xwebd；0: 发给 HA */
    int lights_off;        /* 1: 关闭 Home Assistant 里的所有灯（忽略 path 和 body） */
} ha_cmd_t;

#define Q_N 8
static ha_cmd_t g_q[Q_N];
static int g_qn, g_qr;

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static ha_tab_t g_tab;      /* 最新设备表（线程共享） */
static int g_online = 0;
static int g_dirty = 1;
static time_t g_fast_until = 0;
static int g_dbg;         /* XZ_DEBUG=1 时打印每次轮询的结果 */

/* ---------- 极简 JSON ---------- */
static const char *json_ws(const char *p)
{
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    return p;
}

/* 跳过一个完整的 JSON 值（对象/数组/字符串/数字），返回其后的指针；格式不对返回 NULL */
static const char *json_skip(const char *p)
{
    p = json_ws(p);
    if (*p == '"') {
        p++;
        while (*p && *p != '"') { if (*p == '\\' && p[1]) p++; p++; }
        return *p ? p + 1 : NULL;
    }
    if (*p == '{' || *p == '[') {
        int depth = 0;
        while (*p) {
            if (*p == '"') { p = json_skip(p); if (!p) return NULL; continue; }
            if (*p == '{' || *p == '[') { depth++; p++; }
            else if (*p == '}' || *p == ']') { depth--; p++; if (depth == 0) return p; continue; }
            else p++;
        }
        return NULL;
    }
    while (*p && *p != ',' && *p != '}' && *p != ']') p++;
    return p;
}

/* 取对象 obj 顶层键 key 的值：返回值起始指针，长度 *vlen（字符串不含引号）。没有返回 NULL */
static const char *json_top(const char *obj, const char *key, int *vlen, int *is_str)
{
    int klen_want = (int)strlen(key);
    const char *p = json_ws(obj);
    if (!p || *p != '{') return NULL;
    p++;
    for (;;) {
        p = json_ws(p);
        if (*p != '"') return NULL;              /* '}' 或格式不对 */
        const char *ks = p + 1;
        int klen = 0;
        while (ks[klen] && ks[klen] != '"') klen++;
        p = json_skip(p);                        /* 跳过键 */
        if (!p) return NULL;
        p = json_ws(p);
        if (*p != ':') return NULL;
        p = json_ws(p + 1);
        int match = (klen == klen_want) && (memcmp(ks, key, klen) == 0);
        if (*p == '"') {
            const char *e = p + 1;
            while (*e && *e != '"') { if (*e == '\\' && e[1]) e++; e++; }
            if (match) { *vlen = (int)(e - p - 1); *is_str = 1; return p + 1; }
        } else if (match) {
            const char *e = p;
            while (*e && *e != ',' && *e != '}' && *e != ']') e++;
            while (e > p && (e[-1] == ' ' || e[-1] == '\n')) e--;
            *vlen = (int)(e - p); *is_str = 0; return p;
        }
        p = json_skip(p);                        /* 跳过值 */
        if (!p) return NULL;
        p = json_ws(p);
        if (*p != ',') return NULL;
        p++;
    }
}

/* 取顶层键的值，拷到 out。值里的 \uXXXX 不还原（HA 的 tojson 会把非 ASCII 转成这种形式，
   所以对中文文本要还原） */
static int json_get(const char *obj, const char *key, char *out, int maxlen)
{
    int vlen = 0, is_str = 0;
    const char *v = json_top(obj, key, &vlen, &is_str);
    if (!v || maxlen <= 0) return 0;
    int o = 0;
    for (int i = 0; i < vlen && o < maxlen - 1;) {
        if (is_str && v[i] == '\\' && i + 1 < vlen) {
            char c = v[i + 1];
            if (c == 'n') { out[o++] = '\n'; i += 2; continue; }
            if (c == 't') { out[o++] = '\t'; i += 2; continue; }
            if (c == 'u' && i + 5 < vlen) {
                /* 只处理 BMP 码点； surrogate pair 在 maxlen 不够时会被截断 */
                unsigned cp = 0;
                for (int k = 0; k < 4; k++) {
                    char h = v[i + 2 + k];
                    cp = cp * 16 + (unsigned)((h <= '9') ? h - '0' : (h | 32) - 'a' + 10);
                }
                if (cp >= 0xD800 && cp <= 0xDBFF && i + 11 < vlen && v[i + 6] == '\\' && v[i + 7] == 'u') {
                    unsigned lo = 0;
                    for (int k = 0; k < 4; k++) {
                        char h = v[i + 8 + k];
                        lo = lo * 16 + (unsigned)((h <= '9') ? h - '0' : (h | 32) - 'a' + 10);
                    }
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    i += 12;
                } else {
                    i += 6;
                }
                /* UTF-8 编码 */
                int need = cp < 0x80 ? 1 : cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
                if (o + need > maxlen - 1) break;
                if (need == 1) out[o++] = (char)cp;
                else if (need == 2) { out[o++] = (char)(0xC0 | (cp >> 6)); out[o++] = (char)(0x80 | (cp & 0x3F)); }
                else if (need == 3) { out[o++] = (char)(0xE0 | (cp >> 12)); out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F)); out[o++] = (char)(0x80 | (cp & 0x3F)); }
                else { out[o++] = (char)(0xF0 | (cp >> 18)); out[o++] = (char)(0x80 | ((cp >> 12) & 0x3F)); out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F)); out[o++] = (char)(0x80 | (cp & 0x3F)); }
                continue;
            }
            if (c == '\\' || c == '"') { out[o++] = c; i += 2; continue; }
            if (c == '/') { out[o++] = '/'; i += 2; continue; }
            i++;                                 /* 不认识的转义，去掉反斜杠 */
            continue;
        }
        out[o++] = v[i++];
    }
    out[o] = 0;
    return 1;
}

/* ---------- 运行配置 ----------
   地址和令牌可以写在设备的 XZ_CONF_PATH 里（每行一项 key=value，# 开头是注释），
   没有写的项用 ha_config.h 里的默认值。这样同一个程序文件可以用在不同的设备上，
   发布编译好的程序时也不必带着自己的令牌。支持的项：
     ha_host  ha_port  ha_token    Home Assistant 的地址、端口和长期访问令牌
     fn_host  fn_port              NAS 监控接口的地址和端口
     pc_host  pc_port              电脑信息来源的地址和端口
   地址留空表示没有接这一项：不去连接它，对应的页面也不显示。 */
#define XZ_CONF_PATH "/var/upgrade/xzui.conf"
#ifndef FN_HOST
#define FN_HOST ""
#endif
#ifndef FN_PORT
#define FN_PORT 8091
#endif
#ifndef PC_GW_HOST
#define PC_GW_HOST ""
#endif
#ifndef PC_GW_PORT
#define PC_GW_PORT 8090
#endif

#define XC_VAL_MAX 320
static char g_conf_str[4][XC_VAL_MAX];      /* 下标是 XC_HA_HOST 等 */
static int g_conf_port[3];                  /* 下标是 XC_HA_PORT 等 */
static char g_ha_auth[XC_VAL_MAX + 16];     /* "Bearer <令牌>" */

static void conf_trim(char *s)
{
    int n = (int)strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t')) s[--n] = 0;
    int o = 0;
    while (s[o] == ' ' || s[o] == '\t') o++;
    if (o) memmove(s, s + o, (size_t)(n - o) + 1);
}

int xz_conf_load(void)
{
    snprintf(g_conf_str[XC_HA_HOST], XC_VAL_MAX, "%s", HA_HOST);
    snprintf(g_conf_str[XC_HA_TOKEN], XC_VAL_MAX, "%s", HA_TOKEN);
    snprintf(g_conf_str[XC_FN_HOST], XC_VAL_MAX, "%s", FN_HOST);
    snprintf(g_conf_str[XC_PC_HOST], XC_VAL_MAX, "%s", PC_GW_HOST);
    g_conf_port[XC_HA_PORT] = HA_PORT;
    g_conf_port[XC_FN_PORT] = FN_PORT;
    g_conf_port[XC_PC_PORT] = PC_GW_PORT;
    const char *path = getenv("XZ_CONF");            /* 调试：换一个配置文件 */
    if (!path || !*path) path = XZ_CONF_PATH;
    FILE *f = fopen(path, "r");
    int found = f != NULL;
    if (f) {
        char ln[512];
        while (fgets(ln, sizeof(ln), f)) {
            ln[strcspn(ln, "\r\n")] = 0;
            char *eq = strchr(ln, '=');
            if (!eq || ln[0] == '#') continue;
            *eq = 0;
            conf_trim(ln);
            conf_trim(eq + 1);
            const char *k = ln, *v = eq + 1;
            if (!strcmp(k, "ha_host")) snprintf(g_conf_str[XC_HA_HOST], XC_VAL_MAX, "%s", v);
            else if (!strcmp(k, "ha_token")) snprintf(g_conf_str[XC_HA_TOKEN], XC_VAL_MAX, "%s", v);
            else if (!strcmp(k, "ha_port") && atoi(v) > 0) g_conf_port[XC_HA_PORT] = atoi(v);
            else if (!strcmp(k, "fn_host")) snprintf(g_conf_str[XC_FN_HOST], XC_VAL_MAX, "%s", v);
            else if (!strcmp(k, "fn_port") && atoi(v) > 0) g_conf_port[XC_FN_PORT] = atoi(v);
            else if (!strcmp(k, "pc_host")) snprintf(g_conf_str[XC_PC_HOST], XC_VAL_MAX, "%s", v);
            else if (!strcmp(k, "pc_port") && atoi(v) > 0) g_conf_port[XC_PC_PORT] = atoi(v);
        }
        fclose(f);
    }
    snprintf(g_ha_auth, sizeof(g_ha_auth), "Bearer %s", g_conf_str[XC_HA_TOKEN]);
    return found;
}

const char *xz_conf(int key) { return g_conf_str[key]; }
int xz_conf_port(int key) { return g_conf_port[key]; }
const char *xz_ha_auth(void) { return g_ha_auth; }

/* ---------- HTTP ---------- */

/* 发一次 HTTP/1.0 请求。成功返回 body 长度（放在 resp 开头），失败返回负数 */
static int http_req(const char *ip, int port, const char *auth, const char *method,
                    const char *path, const char *body, char *resp, int cap)
{
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;
    struct timeval tv = { 5, 0 };
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (char *)&tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (char *)&tv, sizeof(tv));
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    sa.sin_addr.s_addr = inet_addr(ip);
    if (connect(s, (struct sockaddr *)&sa, sizeof(sa)) < 0) { close(s); return -1; }

    char req[2048];                 /* 放在栈上：几个线程会同时调用这个函数，不能用共用的缓冲区 */
    int bl = body ? (int)strlen(body) : 0;
    int n = snprintf(req, sizeof(req),
        "%s %s HTTP/1.0\r\nHost: %s\r\nContent-Type: application/json\r\n"
        "Content-Length: %d\r\nConnection: close\r\n%s%s%s\r\n",
        method, path, ip, bl,
        auth ? "Authorization: " : "", auth ? auth : "", auth ? "\r\n" : "");
    if (n < 0 || n >= (int)sizeof(req) - bl) { close(s); return -1; }
    if (bl > 0) memcpy(req + n, body, (size_t)bl);
    n += bl;
    if (send(s, req, (size_t)n, 0) != n) { close(s); return -1; }

    int total = 0;
    while (total < cap - 1) {
        int r = (int)recv(s, resp + total, (size_t)(cap - 1 - total), 0);
        if (r <= 0) break;
        total += r;
    }
    close(s);
    if (total <= 0) return -1;
    resp[total] = 0;
    char *b = strstr(resp, "\r\n\r\n");
    if (!b) return -1;
    int hlen = (int)(b + 4 - resp);
    memmove(resp, b + 4, (size_t)(total - hlen));
    resp[total - hlen] = 0;
    return total - hlen;
}

/* ---------- 文字 ---------- */
const char *weather_cn(const char *s)
{
    if (!s || !*s) return "--";
    if (!strcmp(s, "sunny") || !strcmp(s, "clear-night")) return "晴";
    if (!strcmp(s, "cloudy")) return "多云";
    if (!strcmp(s, "partlycloudy")) return "局部多云";
    if (!strcmp(s, "rainy") || !strcmp(s, "pouring")) return "雨";
    if (!strcmp(s, "snowy") || !strcmp(s, "snowy-rainy")) return "雪";
    if (!strcmp(s, "fog")) return "雾";
    if (!strcmp(s, "windy") || !strcmp(s, "windy-variant")) return "大风";
    if (!strcmp(s, "lightning") || !strcmp(s, "lightning-rainy")) return "雷雨";
    if (!strcmp(s, "hail")) return "冰雹";
    if (!strcmp(s, "exceptional")) return "异常";
    return s;
}

const char *hvac_cn(const char *s)
{
    if (!s || !*s) return "--";
    if (!strcmp(s, "off")) return "关";
    if (!strcmp(s, "cool")) return "制冷";
    if (!strcmp(s, "heat")) return "制热";
    if (!strcmp(s, "auto")) return "自动";
    if (!strcmp(s, "dry")) return "除湿";
    if (!strcmp(s, "fan_only")) return "送风";
    return s;
}

const ha_rel_t *ha_rel_next(const ha_tab_t *t, int idx, int kind, const ha_rel_t *cur)
{
    int from = cur ? (int)(cur - t->rel) + 1 : 0;
    for (int i = from; i < t->nrel; i++)
        if (t->rel[i].dev == idx && (kind < 0 || t->rel[i].kind == kind)) return &t->rel[i];
    return NULL;
}

int ha_rel_is_on(const ha_rel_t *r)
{
    return r->kind == RK_SW && (!strcmp(r->val, "on") || !strcmp(r->val, "playing") || !strcmp(r->val, "open"));
}

void dev_status_text(const ha_tab_t *t, int idx, int *is_on, char *st, int stcap, char *info, int infocap)
{
    const ha_dev_t *d = &t->d[idx];
    info[0] = 0;
    *is_on = 0;
    if (d->stale) { snprintf(st, (size_t)stcap, "离线"); return; }
    if (!strcmp(d->state, "unavailable") || !strcmp(d->state, "unknown")) {
        snprintf(st, (size_t)stcap, "不可用");
        return;
    }
    if (d->type == DT_CLIMATE) {
        *is_on = strcmp(d->state, "off") != 0;
        if (*is_on) snprintf(st, (size_t)stcap, "%s 设 %sC", hvac_cn(d->mode), d->target[0] ? d->target : "--");
        else snprintf(st, (size_t)stcap, "已关闭");
        if (d->extra[0]) snprintf(info, (size_t)infocap, "室温 %sC", d->extra);
    } else if (d->type == DT_OPENING) {
        /* HA 的 open 只表示"没完全关"，位置可能只有 2%：有位置就按位置显示 */
        int pos = d->mode[0] ? atoi(d->mode) : -1;
        if (!strcmp(d->state, "opening") || !strcmp(d->state, "closing")) {
            snprintf(st, (size_t)stcap, "运行中...");
            *is_on = !strcmp(d->state, "opening");
        } else if (pos >= 0) {
            snprintf(st, (size_t)stcap, pos <= 5 ? "已关闭" : pos >= 95 ? "已打开" : "开到 %d%%", pos);
            *is_on = pos >= 50;
        } else {
            snprintf(st, (size_t)stcap, !strcmp(d->state, "closed") ? "已关闭" : "已打开");
            *is_on = !strcmp(d->state, "open");
        }
        /* "开到 49%" 已含位置；其余情况在右下角单独标位置 */
        if (pos >= 0 && !strstr(st, "开到"))
            snprintf(info, (size_t)infocap, "%d%%", pos);
    } else if (d->type == DT_READONLY) {
        if (d->is_weather) {
            snprintf(st, (size_t)stcap, "%s", weather_cn(d->state));
            if (d->extra[0]) snprintf(info, (size_t)infocap, "%s", d->extra);
        } else {
            snprintf(st, (size_t)stcap, "%s %s", d->state, d->extra);
        }
    } else {
        int on = !strcmp(d->state, "on") || !strcmp(d->state, "playing") || !strcmp(d->state, "open");
        int n_sw = d->n_sw, n_btn = d->n_btn;
        if (n_sw == 0 && n_btn == 0) {            /* 单个开关：直接显示开/关 */
            *is_on = on;
            snprintf(st, (size_t)stcap, "%s", on ? "已开启" : "已关闭");
        } else {
            int n_on = on ? 1 : 0;
            for (const ha_rel_t *r = ha_rel_next(t, idx, RK_SW, NULL); r; r = ha_rel_next(t, idx, RK_SW, r))
                if (ha_rel_is_on(r)) n_on++;
            *is_on = n_on > 0;                    /* 多开关设备：有任何一个开着就算开 */
            if (n_sw > 0)
                snprintf(st, (size_t)stcap, n_btn > 0 ? "%d 个开关 %d 个按钮" : "%d 个开关", n_sw + 1, n_btn);
            else
                snprintf(st, (size_t)stcap, "%d 项操作", n_btn);
        }
    }
}

void dev_panel_text(const ha_tab_t *t, int idx, char *out, int cap)
{
    const ha_dev_t *d = &t->d[idx];
    if (d->type == DT_CLIMATE)
        snprintf(out, (size_t)cap, "%s  设定 %sC  室温 %sC",
                 !strcmp(d->state, "off") ? "已关机" : hvac_cn(d->mode),
                 d->target[0] ? d->target : "--", d->extra[0] ? d->extra : "--");
    else if (d->type == DT_OPENING)
        snprintf(out, (size_t)cap, "位置 %s%%", d->mode[0] ? d->mode : "--");
    else if (d->n_sw > 0 || d->n_btn > 0) {
        int n_on = (!strcmp(d->state, "on") || !strcmp(d->state, "playing")) ? 1 : 0;
        for (const ha_rel_t *r = ha_rel_next(t, idx, RK_SW, NULL); r; r = ha_rel_next(t, idx, RK_SW, r))
            if (ha_rel_is_on(r)) n_on++;
        snprintf(out, (size_t)cap, "%d 个开关，%d 个开着", d->n_sw + 1, n_on);
    } else {
        snprintf(out, (size_t)cap, "%s", !strcmp(d->state, "on") || !strcmp(d->state, "playing") ? "运行中" : "已关闭");
    }
}

void dev_info_line(const ha_tab_t *t, int idx, char *out, int cap)
{
    size_t n = 0;
    out[0] = 0;
    for (const ha_rel_t *r = ha_rel_next(t, idx, RK_INFO, NULL); r; r = ha_rel_next(t, idx, RK_INFO, r)) {
        int w = snprintf(out + n, (size_t)cap - n, "%s%s %s", n ? "    " : "", r->name, r->val);
        if (w < 0 || (size_t)w >= (size_t)cap - n) { out[cap - 1] = 0; break; }
        n += (size_t)w;
    }
}

/* ---------- 解析与归组 ---------- */
typedef struct {
    char eid[72], state[32], dev[40], dname[48], fname[56], dom[16];
    const char *x;         /* 属性对象的起点（在响应缓冲里） */
} ent_t;

/* 主实体：能单独成一张卡片的实体。返回排序等级，不是主实体返回 -1 */
static int main_rank(const char *dom, int *type)
{
    if (!strcmp(dom, "climate")) { *type = DT_CLIMATE; return 0; }
    if (!strcmp(dom, "fan")) { *type = DT_TOGGLE; return 1; }
    if (!strcmp(dom, "cover")) { *type = DT_OPENING; return 2; }
    if (!strcmp(dom, "light")) { *type = DT_TOGGLE; return 3; }
    if (!strcmp(dom, "switch") || !strcmp(dom, "input_boolean")) { *type = DT_TOGGLE; return 4; }
    if (!strcmp(dom, "media_player") || !strcmp(dom, "humidifier") || !strcmp(dom, "water_heater")) { *type = DT_TOGGLE; return 5; }
    if (!strcmp(dom, "vacuum")) { *type = DT_TOGGLE; return 6; }
    if (!strcmp(dom, "lock")) { *type = DT_TOGGLE; return 7; }
    return -1;
}

static int same_group(const ha_dev_t *d, const ent_t *e)
{
    if (e->dev[0]) return d->devid[0] && !strcmp(d->devid, e->dev);
    return !d->devid[0] && !strcmp(d->eid, e->eid);
}

static int find_group(const ha_tab_t *t, const ent_t *e)
{
    for (int i = 0; i < t->n; i++)
        if (same_group(&t->d[i], e)) return i;
    return -1;
}

/* 显示名去掉"设备名 "前缀；剩下空就用实体 id 的最后一段 */
static void short_name(char *out, int cap, const ent_t *e)
{
    const char *s = e->fname;
    if (e->dname[0] && !strncmp(s, e->dname, strlen(e->dname)) && s[strlen(e->dname)] == ' ')
        s += strlen(e->dname) + 1;
    if (!s[0]) {
        s = strrchr(e->eid, '.');
        s = s ? s + 1 : e->eid;
    }
    snprintf(out, (size_t)cap, "%s", s);
}

static void update_fields(ha_dev_t *d, const ent_t *e)
{
    char v[48];
    snprintf(d->state, sizeof(d->state), "%s", e->state);
    d->extra[0] = 0; d->mode[0] = 0; d->target[0] = 0; d->tmin[0] = 0; d->tmax[0] = 0;
    v[0] = 0;
    const char *x = e->x;
    if (!x) return;
    if (d->type == DT_CLIMATE) {
        if (json_get(x, "current_temperature", v, sizeof(v)))
            snprintf(d->extra, sizeof(d->extra), "%s", v);
        /* 米家空调用的是 temperature 属性，没有 target_temperature */
        if (!json_get(x, "target_temperature", v, sizeof(v)) || !v[0])
            json_get(x, "temperature", v, sizeof(v));
        if (v[0]) snprintf(d->target, sizeof(d->target), "%s", v);
        if (!json_get(x, "min_temp", d->tmin, sizeof(d->tmin))) d->tmin[0] = 0;
        if (!json_get(x, "max_temp", d->tmax, sizeof(d->tmax))) d->tmax[0] = 0;
        if (json_get(x, "hvac_mode", v, sizeof(v)))
            snprintf(d->mode, sizeof(d->mode), "%s", v);
    } else if (d->type == DT_OPENING) {
        if (json_get(x, "current_position", v, sizeof(v)))
            snprintf(d->mode, sizeof(d->mode), "%s", v);
    } else if (d->is_weather) {
        char u[16] = "C";
        if (json_get(x, "temperature", v, sizeof(v))) {
            json_get(x, "temperature_unit", u, sizeof(u));
            snprintf(d->extra, sizeof(d->extra), "%s%s", v, (u[0] == 'F' || u[0] == 'f') ? "F" : "C");
        }
    } else if (d->type == DT_READONLY) {
        if (json_get(x, "unit_of_measurement", v, sizeof(v)))
            snprintf(d->extra, sizeof(d->extra), "%s", v);
    }
}

static void new_dev(ha_tab_t *t, const ent_t *e, int type, int rank, int is_weather)
{
    if (t->n >= DEV_MAX) return;
    int at = t->n;
    while (at > 0 && t->d[at - 1].rank > rank) at--;
    memmove(&t->d[at + 1], &t->d[at], (size_t)(t->n - at) * sizeof(ha_dev_t));
    ha_dev_t *d = &t->d[at];
    memset(d, 0, sizeof(ha_dev_t));
    snprintf(d->eid, sizeof(d->eid), "%s", e->eid);
    snprintf(d->devid, sizeof(d->devid), "%s", e->dev);
    snprintf(d->dom, sizeof(d->dom), "%s", e->dom);
    d->rank = rank;
    d->type = type;
    d->is_weather = (char)is_weather;
    /* 卡片名：属于设备的用设备名；独立实体用自己的显示名 */
    const char *nm = e->dname[0] ? e->dname : (e->fname[0] ? e->fname : e->eid);
    if (is_weather) nm = "天气";
    snprintf(d->name, sizeof(d->name), "%s", nm);
    short_name(d->short_name, sizeof(d->short_name), e);
    update_fields(d, e);
    t->n++;
}

/* 附属实体是哪一类：开关 / 按钮 / 只读信息（不算附属实体返回 -1） */
static int rel_kind(const ent_t *e)
{
    int type;
    if (main_rank(e->dom, &type) >= 0) return RK_SW;
    if (!strcmp(e->dom, "button")) return RK_BTN;
    if (!strcmp(e->dom, "sensor") || !strcmp(e->dom, "number") || !strcmp(e->dom, "select")) return RK_INFO;
    return -1;
}

/* 把附属实体挂到设备上 */
static void attach(ha_tab_t *t, int di, const ent_t *e)
{
    ha_dev_t *d = &t->d[di];
    int kind = rel_kind(e);
    if (kind < 0) return;
    if (t->nrel >= REL_MAX) return;
    if (kind == RK_INFO && d->n_info >= REL_INFO_MAX) return;   /* 只读信息不用太多 */
    if (d->n_sw + d->n_btn + d->n_info >= REL_PER_DEV) return;
    ha_rel_t *r = &t->rel[t->nrel];
    memset(r, 0, sizeof(ha_rel_t));
    r->dev = (unsigned char)di;
    r->kind = (unsigned char)kind;
    snprintf(r->eid, sizeof(r->eid), "%s", e->eid);
    short_name(r->name, sizeof(r->name), e);
    snprintf(r->val, sizeof(r->val), "%s", e->state);
    if (kind == RK_INFO) {
        char u[16] = "";
        if (strcmp(r->val, "unavailable") && strcmp(r->val, "unknown") &&
            e->x && json_get(e->x, "unit_of_measurement", u, sizeof(u)) && u[0])
            snprintf(r->val + strlen(r->val), sizeof(r->val) - strlen(r->val), "%s", u);
    }
    if (kind == RK_SW) d->n_sw++;
    else if (kind == RK_BTN) d->n_btn++;
    else d->n_info++;
    t->nrel++;
}

/* 解析模板接口的返回：先收下所有实体，再按"设备"归组。
 * 表每次从头重建，所以顺序稳定：先按类型（空调、风扇、窗帘、灯、开关…），同类按 HA 返回顺序。 */
void ha_parse(char *body, ha_tab_t *t)
{
    memset(t, 0, sizeof(ha_tab_t));
    ent_t *ents = malloc(sizeof(ent_t) * FLAT_MAX);
    if (!ents) return;
    int ne = 0;

    const char *p = json_ws(body);
    if (*p == '[') {
        p++;
        for (;;) {
            p = json_ws(p);
            if (*p == ']') break;
            if (*p != '{') { p = json_skip(p); if (!p) break; }
            else {
                char *obj = (char *)p;
                p = json_skip(p);
                if (!p) break;
                char *end = (char *)p;
                char save = *end;
                *end = 0;                       /* 临时截断，处理完恢复 */
                if (ne < FLAT_MAX) {
                    ent_t *e = &ents[ne];
                    memset(e, 0, sizeof(ent_t));
                    int vlen = 0, is_str = 0;
                    const char *a = json_top(obj, "x", &vlen, &is_str);
                    e->x = (a && !is_str && *a == '{') ? a : NULL;
                    json_get(obj, "e", e->eid, sizeof(e->eid));
                    json_get(obj, "s", e->state, sizeof(e->state));
                    json_get(obj, "d", e->dev, sizeof(e->dev));
                    json_get(obj, "n", e->dname, sizeof(e->dname));
                    json_get(obj, "f", e->fname, sizeof(e->fname));
                    const char *dot = strchr(e->eid, '.');
                    /* 实体 id 是 "域.对象名"（climate.xxx）：域在点号前面 */
                    if (dot) snprintf(e->dom, sizeof(e->dom), "%.*s", (int)(dot - e->eid), e->eid);
                    if (e->eid[0]) ne++;
                }
                *end = save;
            }
            p = json_ws(p);
            if (*p != ',') break;
            p++;
        }
    }

    /* 第一遍：每个设备（按主实体的类型等级）建一张卡片 */
    for (int r = 0; r <= 7; r++) {
        for (int i = 0; i < ne; i++) {
            int type;
            if (main_rank(ents[i].dom, &type) != r) continue;
            if (find_group(t, &ents[i]) >= 0) continue;
            new_dev(t, &ents[i], type, r, 0);
        }
    }
    for (int i = 0; i < ne; i++)                /* 天气：单独一张只读卡片 */
        if (!strcmp(ents[i].dom, "weather") && find_group(t, &ents[i]) < 0)
            new_dev(t, &ents[i], DT_READONLY, 8, 1);

    /* 第二遍：其余实体挂到所属设备上。只有传感器、按钮的设备（手环、门锁…）没有卡片，直接跳过。
       分两轮：先挂开关和按钮（能操作的），再挂数值、传感器这些只读信息，
       这样数量到上限时被挤掉的是信息而不是开关。 */
    for (int round = 0; round < 2; round++) {
        for (int i = 0; i < ne; i++) {
            int di = find_group(t, &ents[i]);
            if (di < 0) continue;
            if (!strcmp(t->d[di].eid, ents[i].eid)) continue;  /* 主实体自己 */
            if ((rel_kind(&ents[i]) == RK_INFO) != (round == 1)) continue;
            attach(t, di, &ents[i]);
        }
    }

    /* 卡片排序：天气最前 → 其余按原顺序 → 不可用/离线（stale 或 state=unavailable/unknown）最后。
       rel 的 dev 下标随卡片一起重映射，保证附属实体还挂在正确设备上。 */
    {
        int n = t->n;
        if (n > 1) {
            static int key[DEV_MAX], ord[DEV_MAX], newpos[DEV_MAX];
            for (int i = 0; i < n; i++) {
                const ha_dev_t *d = &t->d[i];
                int k;
                if (d->is_weather) k = 0;
                else if (d->stale || !strcmp(d->state, "unavailable") || !strcmp(d->state, "unknown")) k = 2;
                else k = 1;
                key[i] = k; ord[i] = i;
            }
            /* 稳定排序：按 (key, 原下标) 升序 */
            for (int i = 1; i < n; i++) {
                int j = i;
                while (j > 0 && (key[ord[j]] < key[ord[j-1]]
                                || (key[ord[j]] == key[ord[j-1]] && ord[j] < ord[j-1]))) {
                    int tmp = ord[j]; ord[j] = ord[j-1]; ord[j-1] = tmp; j--;
                }
            }
            ha_dev_t sd[DEV_MAX];
            for (int i = 0; i < n; i++) {
                sd[i] = t->d[ord[i]];
                newpos[ord[i]] = i;
            }
            for (int i = 0; i < n; i++) t->d[i] = sd[i];
            for (int r = 0; r < t->nrel; r++)
                t->rel[r].dev = (unsigned char)newpos[t->rel[r].dev];
        }
    }
    free(ents);
}

/* ---------- 后台线程 ---------- */
static int q_pop(ha_cmd_t *out)
{
    pthread_mutex_lock(&g_mu);
    int got = 0;
    if (g_qr != g_qn) {
        *out = g_q[g_qr];
        g_qr = (g_qr + 1) % Q_N;
        got = 1;
    }
    pthread_mutex_unlock(&g_mu);
    return got;
}

static int q_push(const ha_cmd_t *c)
{
    pthread_mutex_lock(&g_mu);
    int ok = 0;
    if ((g_qn + 1) % Q_N != g_qr) {
        g_q[g_qn] = *c;
        g_qn = (g_qn + 1) % Q_N;
        ok = 1;
    }
    pthread_mutex_unlock(&g_mu);
    return ok;
}

/* 关闭 Home Assistant 里的所有灯。这个版本的 Home Assistant 不支持用 entity_id: all 一次指定全部
   （实测返回 400），所以分两步：先用模板接口查出所有灯，再一次性关闭。
   两步都在后台线程里做，结果放在 g_lo_state、g_lo_count 里。 */
static volatile int g_lo_state = 0;      /* 0 没有进行中的请求；1 进行中；2 成功；3 失败 */
static volatile int g_lo_count = 0;      /* 成功时是灯的数量 */

static void lights_off_do(int dry_run)
{
    static const char list_req[] =
        "{\"template\":\"{{ states.light | map(attribute='entity_id') | join(',') }}\"}";
    static char resp[2048];
    char list[1200];
    int o = 0;
    int len = http_req(xz_conf(XC_HA_HOST), xz_conf_port(XC_HA_PORT), xz_ha_auth(), "POST", "/api/template",
                       list_req, resp, 1024);
    /* 模板接口返回的是纯文本，内容形如 light.a,light.b */
    if (len > 0) {
        for (int i = 0; i < len && resp[i] != '\n' && o < (int)sizeof(list) - 1; i++) list[o++] = resp[i];
    }
    list[o] = 0;
    g_lo_count = 0;
    if (!o) { g_lo_state = 3; return; }
    for (int i = 0; i < o; i++) if (list[i] == ',') g_lo_count++;
    g_lo_count++;
    if (dry_run) { g_lo_state = 2; return; }       /* 只测试查询这一步，不真的关灯 */
    char body[1280];
    snprintf(body, sizeof(body), "{\"entity_id\":\"%s\"}", list);
    int r = http_req(xz_conf(XC_HA_HOST), xz_conf_port(XC_HA_PORT), xz_ha_auth(), "POST",
                     "/api/services/light/turn_off", body, resp, 256);
    g_lo_state = r >= 0 ? 2 : 3;
}

int ha_lights_off_request(int dry_run)
{
    if (!xz_conf(XC_HA_HOST)[0]) return -1;
    ha_cmd_t c;
    memset(&c, 0, sizeof(c));
    c.lights_off = dry_run ? 2 : 1;
    if (!q_push(&c)) return -1;
    g_lo_state = 1;
    return 0;
}

/* 查询"关闭所有灯"的结果：0 没有请求或正在进行，1 成功（*count 是灯的数量），-1 失败 */
int ha_lights_off_result(int *count)
{
    if (count) *count = g_lo_count;
    if (g_lo_state == 2) return 1;
    if (g_lo_state == 3) return -1;
    return 0;
}

static void *ha_worker(void *arg)
{
    (void)arg;
    ha_tab_t *tab = malloc(sizeof(ha_tab_t));
    char *resp = malloc(RESP_CAP);
    ha_cmd_t c;
    time_t last = 0;
    if (!tab || !resp) { free(tab); free(resp); return NULL; }

    for (;;) {
        time_t now = time(NULL);
        int fast = now < g_fast_until;

        /* 执行控制命令 */
        while (q_pop(&c)) {
            if (c.lights_off) {
                if (xz_conf(XC_HA_HOST)[0]) lights_off_do(c.lights_off == 2);
                else g_lo_state = 3;
            }
            else if (c.local) http_req("127.0.0.1", 8080, NULL, "POST", c.path, NULL, resp, 256);
            else if (xz_conf(XC_HA_HOST)[0])
                http_req(xz_conf(XC_HA_HOST), xz_conf_port(XC_HA_PORT), xz_ha_auth(), "POST", c.path,
                         c.body[0] ? c.body : NULL, resp, 512);
            g_fast_until = time(NULL) + HA_FAST_LAST;
            last = 0;
        }

        /* 轮询（没有配置 Home Assistant 的地址时不轮询） */
        if (xz_conf(XC_HA_HOST)[0] && now - last >= (fast ? HA_FAST_SEC : HA_POLL_SEC)) {
            last = now;
            int ok = 0;
            int len = http_req(xz_conf(XC_HA_HOST), xz_conf_port(XC_HA_PORT), xz_ha_auth(), "POST", "/api/template",
                               HA_REQ_BODY, resp, RESP_CAP);
            if (len > 0) {
                ha_parse(resp, tab);
                ok = tab->n > 0;
            }
            if (g_dbg) {
                printf("ha poll: http=%d", len);
                if (len > 0) printf(" devices=%d related=%d head=%.60s", tab->n, tab->nrel, resp);
                printf("\n");
                fflush(stdout);
            }
            pthread_mutex_lock(&g_mu);
            if (ok != g_online || tab->n != g_tab.n || tab->nrel != g_tab.nrel ||
                memcmp(tab, &g_tab, sizeof(ha_tab_t))) {
                g_tab = *tab;
                g_online = ok;
                g_dirty = 1;
            }
            pthread_mutex_unlock(&g_mu);
        }
        usleep(150000);
    }
    return NULL;
}

int ha_start_worker(void)
{
    pthread_t tid;
    g_dbg = getenv("XZ_DEBUG") != NULL;
    signal(SIGPIPE, SIG_IGN);
    xz_conf_load();                     /* 先读配置，再启动各个线程 */
    return pthread_create(&tid, NULL, ha_worker, NULL);
}

int ha_snapshot(ha_tab_t *out)
{
    pthread_mutex_lock(&g_mu);
    *out = g_tab;
    int n = g_tab.n;
    pthread_mutex_unlock(&g_mu);
    return n;
}

int ha_online(void)
{
    pthread_mutex_lock(&g_mu);
    int r = g_online;
    pthread_mutex_unlock(&g_mu);
    return r;
}

int ha_take_dirty(void)
{
    pthread_mutex_lock(&g_mu);
    int d = g_dirty;
    g_dirty = 0;
    pthread_mutex_unlock(&g_mu);
    return d;
}

int ha_control(const char *eid, const char *service, const char *extra_json)
{
    ha_cmd_t c;
    memset(&c, 0, sizeof(c));
    char dom[24];
    int i = 0;
    for (; eid[i] && eid[i] != '.' && i < (int)sizeof(dom) - 1; i++) dom[i] = eid[i];
    dom[i] = 0;
    snprintf(c.path, sizeof(c.path), "/api/services/%s/%s", dom, service);
    if (extra_json && *extra_json)
        snprintf(c.body, sizeof(c.body), "{\"entity_id\":\"%s\",%s}", eid, extra_json);
    else
        snprintf(c.body, sizeof(c.body), "{\"entity_id\":\"%s\"}", eid);
    return q_push(&c);
}

int xz_local_post(const char *path)
{
    ha_cmd_t c;
    memset(&c, 0, sizeof(c));
    c.local = 1;
    snprintf(c.path, sizeof(c.path), "%s", path);
    return q_push(&c);
}

/* 电脑信息来源的查询接口：地址和端口在运行配置的 pc_host、pc_port 里（见 xz_conf_load）。
   没有配置时返回负数。 */
int xz_pc_call(const char *tool, const char *arguments_json, char *buf, int cap)
{
    char body[192];
    if (!xz_conf(XC_PC_HOST)[0]) return -1;
    int n = snprintf(body, sizeof(body),
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"%s\",\"arguments\":%s}}", tool, arguments_json);
    if (n < 0 || n >= (int)sizeof(body)) return -1;
    return http_req(xz_conf(XC_PC_HOST), xz_conf_port(XC_PC_PORT), NULL, "POST", "/mcp", body, buf, cap);
}

/* NAS 监控信息：GET http://<fn_host>:<fn_port>/fnos。没有配置时返回负数 */
int xz_fn_fetch(char *buf, int cap)
{
    if (!xz_conf(XC_FN_HOST)[0]) return -1;
    return http_req(xz_conf(XC_FN_HOST), xz_conf_port(XC_FN_PORT), NULL, "GET", "/fnos", NULL, buf, cap);
}
