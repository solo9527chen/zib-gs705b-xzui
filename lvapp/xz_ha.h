/* xz_ha.h - Home Assistant 数据层接口（不依赖 LVGL）
 *
 * 组织方式是"按设备"：一张卡片对应一个 HA 设备（或一个不属于任何设备的独立实体）。
 * 米家设备会带几十个附属实体（摆风、辅热、指示灯、风速、各种按钮），它们不单独占卡片，
 * 而是挂在设备上，在设备的控制面板里显示和操作。
 */
#ifndef XZ_HA_H
#define XZ_HA_H

#define DEV_MAX     40    /* 卡片（设备）上限 */
#define REL_MAX     160   /* 所有设备的附属实体合计上限 */
#define REL_PER_DEV 16    /* 每个设备最多带多少个附属实体 */
#define REL_INFO_MAX 6    /* 其中只读信息（数值/传感器）最多几个 */

#define DT_TOGGLE   0     /* 开关型：灯/开关/风扇/播放器等，可开/关 */
#define DT_CLIMATE  1     /* 空调：模式 + 温度 */
#define DT_READONLY 2     /* 只显示 */
#define DT_OPENING  3     /* 窗帘：开/停/关 */

/* 附属实体类型 */
#define RK_SW   0         /* 开关型：同设备的其他开关/灯，可开/关 */
#define RK_BTN  1         /* 按钮：按一下执行一次动作 */
#define RK_INFO 2         /* 只读信息：数值、档位、带单位的传感器 */

typedef struct {
    char eid[64];           /* 主实体 id */
    char short_name[40];    /* 主实体自己的名字（去掉设备名前缀），多开关设备用 */
    char name[48];          /* 卡片名：设备名；独立实体用显示名 */
    char devid[40];         /* 所属设备 id；空 = 不属于任何设备 */
    char dom[16];          /* 域：climate / media_player ... */
    int rank;               /* 排序等级，越小越靠前 */
    int type;
    char is_weather;
    char state[40];
    char extra[48];         /* climate: 当前室温；weather: 气温；sensor: 单位 */
    char mode[24];          /* climate: hvac_mode；cover: 当前位置% */
    char target[16];        /* climate: 目标温度 */
    char tmin[8], tmax[8];  /* climate: 温度上下限 */
    unsigned char n_sw, n_btn, n_info;   /* 附属实体计数 */
    char stale;             /* 这次 HA 没有返回它 */
} ha_dev_t;

typedef struct {
    unsigned char dev;      /* 所属设备在表里的下标 */
    unsigned char kind;     /* RK_* */
    char eid[64];
    char name[40];
    char val[32];           /* 当前值（info 用） */
} ha_rel_t;

typedef struct {
    ha_dev_t d[DEV_MAX];
    ha_rel_t rel[REL_MAX];
    int n, nrel;
} ha_tab_t;

/* 启动后台线程（轮询 + 执行控制命令）。成功返回 0 */
int ha_start_worker(void);

/* 取一份当前设备表快照，返回设备数 */
int ha_snapshot(ha_tab_t *out);

/* HA 最近一次轮询是否成功 */
int ha_online(void);

/* 自上次调用后设备表是否有变化（调用后清除标志） */
int ha_take_dirty(void);

/* 控制实体（异步，由后台线程执行）。extra_json 形如 "\"temperature\":26.5"，可为 NULL */
int ha_control(const char *eid, const char *service, const char *extra_json);

/* 请求设备本机 xwebd(127.0.0.1:8080) 的接口（异步），如 /api/assistant/abort */
int xz_local_post(const char *path);

/* 请求关闭 Home Assistant 里的所有灯（异步，由后台线程执行：先查出所有灯，再一次性关闭）。成功返回 0。
   dry_run 不为 0 时只查出灯的数量，不真的关灯（测试用） */
int ha_lights_off_request(int dry_run);

/* 查询"关闭所有灯"的结果：0 还没有结果，1 成功（*count 是灯的数量），-1 失败 */
int ha_lights_off_result(int *count);

/* 同步调用电脑信息来源的一个查询接口。
   tool 是带 pc__ 前缀的工具名，arguments_json 是参数的 JSON 文本，没有参数时传 "{}"。
   成功返回响应体长度，把 JSON 写进 buf；失败返回负数。 */
int xz_pc_call(const char *tool, const char *arguments_json, char *buf, int cap);

/* 同步取 NAS 监控信息（GET <fn_host>:<fn_port>/fnos），成功返回响应体长度写入 buf */
int xz_fn_fetch(char *buf, int cap);

/* ---- 运行配置 ---- */
enum { XC_HA_HOST, XC_HA_TOKEN, XC_FN_HOST, XC_PC_HOST };    /* xz_conf() 的参数：地址和令牌 */
enum { XC_HA_PORT, XC_FN_PORT, XC_PC_PORT };                 /* xz_conf_port() 的参数：端口 */

/* 读取配置文件 /var/upgrade/xzui.conf（没有的项用编译时的默认值）。程序启动时调用一次。
   返回 1 表示找到了配置文件 */
int xz_conf_load(void);

/* 地址和令牌。地址没有配置时是空字符串 */
const char *xz_conf(int key);

/* 端口 */
int xz_conf_port(int key);

/* 访问 Home Assistant 时用的验证头："Bearer <令牌>" */
const char *xz_ha_auth(void);

/* ---- 给界面用的文字 ---- */
const char *weather_cn(const char *s);
const char *hvac_cn(const char *s);

/* 生成卡片文字。is_on: 是否算"开启"（高亮用）；st: 状态行；info: 右下角附加信息 */
void dev_status_text(const ha_tab_t *t, int idx, int *is_on, char *st, int stcap, char *info, int infocap);

/* 生成控制面板里的状态行 */
void dev_panel_text(const ha_tab_t *t, int idx, char *out, int cap);

/* 遍历某设备的附属实体：kind 填 RK_* 或 -1 表示全部。cur 传 NULL 取第一个；没有更多返回 NULL */
const ha_rel_t *ha_rel_next(const ha_tab_t *t, int idx, int kind, const ha_rel_t *cur);

/* 附属的开关型实体是否处于开启 */
int ha_rel_is_on(const ha_rel_t *r);

/* 把某设备的只读信息（数值/档位/传感器）拼成一行文字 */
void dev_info_line(const ha_tab_t *t, int idx, char *out, int cap);

/* 测试用：直接解析一份模板接口返回的文本 */
void ha_parse(char *body, ha_tab_t *t);

#endif
