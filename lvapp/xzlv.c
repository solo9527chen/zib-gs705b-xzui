/* xzlv.c - 智伴 GS705B 信息面板（LVGL 版）：智能家居 / 飞牛信息 / 电脑信息
 *
 * 屏幕：/dev/fb0 是竖向 480 列 x 800 行的 RGB565 帧缓存，界面按横向 800x480 画。
 *       LVGL 每画完一块变化区域，就把这块区域从绘图缓冲拷到帧缓存；
 *       可见屏幕上没有"先清空再出现"的中间状态，所以不闪。
 * 字体：设备自带 /usr/local/resource/gb2312.ttf，用 stb_truetype 实时光栅化 + 字形缓存，
 *       接到 LVGL 的字体回调上，所以不用生成字库文件，任意字号都能显示中文。
 * HA  ：xz_ha.c 在后台线程轮询 Home Assistant；界面只负责显示和下发控制。
 * 对话：原厂桌面被替身程序顶替时，对话界面由 xzui 自己绘制（见"对话"一节）；
 *       原厂桌面还在运行时，小智对话期间 xzui 让出屏幕（见"让屏"一节）。
 * 设置：Wi-Fi、呼吸灯、大音量模式等由 xzui 按原厂接口库的格式给原厂服务发消息来完成（见"原厂服务调用"一节）。
 */
#include <errno.h>
#include <dirent.h>
#include <mqueue.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/types.h>
#include <sys/reboot.h>
#include <sys/statfs.h>
#include <ucontext.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>

#include "lvgl.h"
#include "xz_ha.h"

#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"

/* ================= 常量 ================= */
#define SCR_W 800
#define SCR_H 480
#define TOP_H 56              /* 顶栏高度 */
#define BOT_H 0               /* 没有底栏，页面一直铺到屏幕最下面 */
#define LOG_PATH "/var/upgrade/xiaozhi.log"
#define FONT_PATH "/usr/local/resource/gb2312.ttf"
#define TOUCH_DEV "/dev/input/event2"
#define HA_PER_PAGE 6
#define HA_PAGE_MAX 7         /* 智能家居最多 7 页（DEV_MAX / 6） */

/* 配色：纯黑的背景加几团冷色光晕，卡片是淡淡的透明玻璃，文字以白色和灰色为主。
   绿色只表示"开启"，红色只表示危险或出错，橙黄色表示偏高；青色只用在对话页的眼睛和"我说的话"上。
   C_PANEL 和 C_ON_BG 是两种"玻璃卡片"的底色，由 obj_set_bg 解释成半透明的填充，见它的说明。 */
#define C_BG      0x000000   /* 背景：纯黑 */
#define C_PANEL   0x14151A   /* 卡片：一层很淡的白色玻璃 */
#define C_BORDER  0x3A3A3C   /* 细边线：白色叠在深色上约 22% */
#define C_TEXT    0xF2F2F7   /* 主要文字 */
#define C_DIM     0x9898A0   /* 次要文字 */
#define C_ACCENT  0xDCE4EC   /* 数值、圆环的读数段、页码圆点：接近白色 */
#define C_ON_BG   0x0B3A24   /* 开启状态的卡片：淡绿色玻璃 */
#define C_ON_BD   0x30D158   /* 开启、正常：绿色 */
#define C_WARN    0xFF453A   /* 危险、出错：红色 */
#define C_AMBER   0xFFB340   /* 警示色：占用率偏高但还不危险 */
#define C_BLACK   0x000000
#define C_BTN     0x232326   /* 没有选中的按钮、开关的轨道 */
#define C_BTN_PR  0x636366   /* 选中的按钮、按下去的时候 */
#define C_GLASS   0x0E0E12   /* 浮在内容上面的玻璃层（音量条、控制面板、对话框）：很深的半透明底 */
#define C_GLASS_BD 0x48484A  /* 玻璃层和选中按钮的边线：白色约 28% */
#define C_CYAN    0x64D2FF   /* 青色：只用在对话页的眼睛和"我说的话"上 */

#define C(lv) lv_color_hex(lv)

/* 前置声明 */
static void panel_btn_cb(lv_event_t *e);
static void fn_detail_show(int k);
static void scr_sec_set(int i);         /* 设置页：设置息屏时间 */
static void bright_set(int i);          /* 设置页：设置屏幕亮度 */
static int xz_mq_send(const char *dest, uint32_t type, const char *text);
static void yield_begin(uint32_t delay_ungrab_ms);
static void bright_apply(void);        /* 把屏幕亮度改成选定的档位 */
static int launcher_is_stub(void);     /* 原厂桌面是否已被替身程序顶替 */
static void fb_takeover(void);         /* 替身模式下：开屏并让屏幕显示第 0 个缓冲 */
static void dlg_session(int active);   /* 对话开始或结束时切换到对话页、或者回到原来的页面 */
static void dlg_poll_mq(void);         /* 读取替身程序转交来的消息 */
static void dlg_log_line(char *ln);    /* 从小智的日志里取"我说的话" */
static void sheet_close(void);         /* 关闭二级界面（Wi-Fi 列表、关于本机）和密码键盘、确认框 */
static void wf_sheet_open(void);       /* 打开 Wi-Fi 列表 */
static void about_sheet_open(void);    /* 打开"关于本机" */
static void kb_key(int i);             /* 密码键盘：按下了第 i 个键 */
static void kb_render(void);           /* 密码键盘：按当前的输入和大小写状态重画 */
static void cfm_open(int kind, int arg);   /* 打开确认框：kind 1 恢复原厂界面，2 忘记列表里第 arg 个网络 */
static void cfm_close(void);           /* 关闭确认框 */
static void cfm_yes(void);             /* 确认框里点了"确定" */
static void kb_close(void);            /* 关闭密码键盘 */
static void wf_scan_start(void);       /* 让后台线程扫描一次 */
static void wf_row_click(int i);       /* 点了 Wi-Fi 列表里的第 i 个网络 */
static void loud_set(int on);          /* 设置大音量模式 */
static void led_set(int on);           /* 设置呼吸灯 */
static void settings_refresh(void);    /* 设置页和 Wi-Fi 列表：把后台线程拿到的数据显示出来 */
static void tv_loop_check(void);       /* 循环翻页：拖出第一页或最后一页的边界后跳到另一头 */
#define WF_MAX 16                      /* Wi-Fi 列表里最多放多少个网络 */
static lv_obj_t *g_sheet, *g_kb, *g_cfm;   /* 二级界面、密码键盘、确认框；没有打开时为空 */
static int g_kb_show;                  /* 密码键盘：1 表示把密码显示成文字，否则显示成星号 */
static void dlg_set_state(const char *st);   /* 更新对话页上的状态文字 */
static void dlg_wait_start(void);      /* 按了对话键：先切到对话页，等小智开始对话 */
static lv_obj_t *g_ha_empty;      /* 没有设备时智能家居页上的提示 */
static void vol_set(int v);
static void vol_step(int delta);
static void volpop_show(void);
static void handle_home_key(void);   /* 主页键（按键码 102）：回到 xzui 第一屏最上方（定义在后面） */
static void handle_back_key(void);   /* 返回键（按键码 30）：返回上一级（定义在后面） */
static void handle_wake_key(void);   /* 顶部的独立对话键（按键码 167）：唤醒小智并让屏（定义在后面） */
static lv_obj_t *fn_card(lv_obj_t *parent, int x, int y, int w, int h, const char *title);  /* 通用卡（飞牛/电脑页共用） */
static lv_obj_t *fn_arc(lv_obj_t *parent, int x, int y, int size, lv_obj_t **lbl_out, const char *txt);
static int g_vol = 0;             /* 系统音量 0-40（见"音量"一节）；按下音量键时会先读取当前的值 */
static int g_stub;                /* 1：原厂桌面已被替身程序顶替（见"替身模式"一节） */

/* ================= 显示：后台缓冲 + 旋转拷贝 ================= */
static int g_fb_fd = -1;
static uint8_t *g_fb;
static int g_fb_line;                       /* 帧缓存每行字节数 */
static int g_fb_vh;                         /* 帧缓存虚拟高度（= yres_virtual，双缓冲时 = 2*SCR_H） */
static int g_fb_yoff;                       /* 当前显示缓冲的 yoffset（launcher 停在 800=buffer1） */
static size_t g_fb_base;                    /* 显示缓冲起始字节偏移 = yoff * line */
static lv_disp_draw_buf_t g_draw_buf;
static lv_disp_drv_t g_disp_drv;
static lv_color16_t g_back[SCR_W * SCR_H];  /* LVGL 的绘图缓冲（不直接对应屏幕） */

static int g_perf_on;
static int g_yield;   /* 1：屏幕让给原厂对话界面，不写帧缓存（逻辑见下面"让屏"一节） */
static uint32_t g_perf_blits, g_perf_px, g_perf_blit_ms_max, g_perf_handler_ms_max;

static uint32_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)ts.tv_sec * 1000u + (uint32_t)ts.tv_nsec / 1000000u;
}

/* 把刚画好的一块区域拷到帧缓存。
 * src 是这块区域在绘图缓冲里的起点，src_w 是行距（= 区域宽度）。
 * 界面是横向 800x480，帧缓存却是竖向 480 列 x 800 行：界面坐标 (x,y) 的像素在帧缓存的
 * 第 x 行、第 (479 - y) 列（之前手指画线验证过，xzha 的 put_h 也是这个关系）。
 * 所以界面的一个竖列 = 帧缓存的一整行；列下标是倒序的，只能逐像素拷。 */
/* 把界面第 xa..xb 列拷到帧缓存（src 已对到这块区域的左上角，src_w 是行距，col0 是这块区域最上面一行
   在帧缓存行里的列下标，往下逐行递减）。
 * 实测（fbbench）：帧缓存本身的写入很快（整屏 8 字节一次写不到 1ms），慢的是"读"——界面上竖着相邻的
 * 像素在绘图缓冲里隔了整整一行，一列一列地读，每次读的都是另一条缓存行，整屏要 8ms 以上。
 * 所以改成每次处理 4 行：这 4 行在同一竖条里的像素是挨着的（每行 64 字节），读进来就把整条竖带
 * （最多 32 列）全用上；而且界面上相邻的 4 行正好对应帧缓存同一行里相邻的 4 个像素，
 * 凑成 8 字节一次写入。 */
static void blit_strip(uint8_t *base, int line, int xa, int xb, const uint16_t *src, int src_w, int col0, int n)
{
    /* 第 i 行写在列 col0-i。4 行一组（第 i..i+3 行占列 col0-i-3 .. col0-i）要求起始列是 4 的倍数 */
    int i0 = 0;
    while (i0 + 4 <= n && ((col0 - i0 - 3) & 3)) i0++;
    int i1 = n;
    while (i1 > i0 + 4 && ((col0 - (i1 - 4) - 3) & 3)) i1--;
    for (int x = xa; x <= xb; x++) {          /* 开头、结尾凑不成一组的几个像素 */
        uint16_t *row = (uint16_t *)(base + (size_t)x * line);
        const uint16_t *s = src + (x - xa);
        for (int i = 0; i < i0; i++) row[col0 - i] = s[i * src_w];
        for (int i = i1; i < n; i++) row[col0 - i] = s[i * src_w];
    }
    for (int i = i0; i + 4 <= i1; i += 4) {
        int c = col0 - i - 3;
        for (int x = xa; x <= xb; x++) {
            const uint16_t *s = src + (x - xa) + i * src_w;
            /* 从低地址到高地址依次是第 i+3、i+2、i+1、i 行 */
            uint64_t v = (uint64_t)(uint32_t)s[3 * src_w]
                       | ((uint64_t)(uint32_t)s[2 * src_w] << 16)
                       | ((uint64_t)(uint32_t)s[src_w] << 32)
                       | ((uint64_t)(uint32_t)s[0] << 48);
            *(uint64_t *)((uint16_t *)(base + (size_t)x * line) + c) = v;
        }
    }
}

/* 把界面横向排列的一块区域转成帧缓存的方向，写到 base 指的缓冲里
 * （base 是帧缓存里的一个缓冲，或者下面的快照；line 是它每行的字节数） */
static void blit_to_buf(uint8_t *base, int line, const lv_area_t *a, const uint16_t *src, int src_w)
{
    int x1 = a->x1, x2 = a->x2, y1 = a->y1, y2 = a->y2;
    if (x1 < 0) x1 = 0;
    if (y1 < 0) y1 = 0;
    if (x2 > SCR_W - 1) x2 = SCR_W - 1;
    if (y2 > SCR_H - 1) y2 = SCR_H - 1;
    if (x1 > x2 || y1 > y2) return;
    src += (x1 - a->x1) + (y1 - a->y1) * src_w;
    int n = y2 - y1 + 1;
    int col0 = SCR_H - 1 - y1;
    int xl = x1, xr = x2;
    while (xl <= xr) {
        int xe = xr - xl < 32 ? xr : xl + 31;
        blit_strip(base, line, xl, xe, src + (xl - x1), src_w, col0, n);
        xl = xe + 1;
        if (xl > xr) break;
        int xs = xr - 31 < xl ? xl : xr - 31;
        blit_strip(base, line, xs, xr, src + (xs - x1), src_w, col0, n);
        xr = xs - 1;
    }
}

/* 快照：最近画好的整幅画面，按帧缓存的方向存放（第 x 行 = 界面第 x 列，行内第 479-y 个像素 = 界面第 y 行）。
 * 主线程每画完一块就把它转着存进快照；要往屏幕上放整幅画面时（LVGL 画完一块、launcher 翻页后补帧、
 * 对话结束接管屏幕）直接从快照按行拷过去——按行拷是顺序读写，8 字节一次，比现场转置快好几倍
 * （实测转置整屏约 3ms，按行拷约 1ms）。补帧线程也只读快照，不会读到主线程画了一半的画面。 */
static uint16_t g_snapT[SCR_W][SCR_H] __attribute__((aligned(16)));

/* 把快照的第 x 行里第 c0..c0+n-1 个像素拷到 base 这一行（中间 8 字节对齐的部分 8 字节一次拷） */
static void row_copy(uint8_t *base, int line, int x, int c0, int n)
{
    const uint16_t *s = g_snapT[x] + c0;
    uint16_t *d = (uint16_t *)(base + (size_t)x * line) + c0;
    int i = 0;
    while (i < n && ((c0 + i) & 3)) { d[i] = s[i]; i++; }
    for (; i + 4 <= n; i += 4) *(uint64_t *)(d + i) = *(const uint64_t *)(s + i);
    for (; i < n; i++) d[i] = s[i];
}

/* 快照有 768KB，不在缓存里。拷之前先把后面几行预取进来，等拷到时数据已经到了
 * （不预取的话每次读都要等内存，整屏要 3ms 以上） */
#define SNAP_PREFETCH 6
static void row_prefetch(int x, int c0, int n)
{
    for (int c = c0 & ~31; c < c0 + n; c += 32) __builtin_prefetch(g_snapT[x] + c);   /* 32 个像素 = 64 字节 */
}

/* 把快照里 a 这块区域拷到 base 指的帧缓存缓冲（只写当前显示的缓冲，见 cover_thread 的说明）。
 * 行从左右两边往中间交替着拷：不管屏幕从哪一边开始扫描，刚翻页后原厂画面露出的那一条都只有一半宽 */
static void snap_show(uint8_t *base, int line, const lv_area_t *a)
{
    int x1 = a->x1 < 0 ? 0 : a->x1, x2 = a->x2 > SCR_W - 1 ? SCR_W - 1 : a->x2;
    int y1 = a->y1 < 0 ? 0 : a->y1, y2 = a->y2 > SCR_H - 1 ? SCR_H - 1 : a->y2;
    if (x1 > x2 || y1 > y2) return;
    /* 界面第 y1..y2 行 = 行内第 479-y2 .. 479-y1 个像素 */
    int c0 = SCR_H - 1 - y2, n = y2 - y1 + 1;
    for (int xl = x1, xr = x2; xl <= xr; xl++, xr--) {
        for (int k = 1; k <= SNAP_PREFETCH; k++) {
            if (xl + k <= x2) row_prefetch(xl + k, c0, n);
            if (xr - k > xl + k - 1 && xr - k >= x1) row_prefetch(xr - k, c0, n);
        }
        row_copy(base, line, xl, c0, n);
        if (xl != xr) row_copy(base, line, xr, c0, n);
    }
}

/* LVGL 每画完一块区域调用一次。这块区域已经完整画好（背景 + 上面所有控件），
 * 直接拷到屏幕即可：可见屏幕从头到尾不会出现"先清空再出现"的中间状态，所以不闪。 */
static void flush_cb(lv_disp_drv_t *drv, const lv_area_t *area, lv_color_t *color_p)
{
    lv_area_t a = *area;
    if (g_yield) {                       /* 屏幕让给原厂对话界面期间一个像素都不写 */
        lv_disp_flush_ready(drv);
        return;
    }
    if (a.x2 >= 0 && a.y2 >= 0 && a.x1 < SCR_W && a.y1 < SCR_H) {
        uint32_t t0 = g_perf_on ? now_ms() : 0;
        /* 先转着存进快照，再从快照按行拷到当前显示的缓冲 */
        blit_to_buf((uint8_t *)g_snapT, SCR_H * 2, &a, (const uint16_t *)color_p, area->x2 - area->x1 + 1);
        snap_show(g_fb + g_fb_base, g_fb_line, &a);
        if (g_perf_on) {
            g_perf_blits++;
            g_perf_px += (uint32_t)(a.x2 - a.x1 + 1) * (uint32_t)(a.y2 - a.y1 + 1);
            uint32_t dt = now_ms() - t0;
            if (dt > g_perf_blit_ms_max) g_perf_blit_ms_max = dt;
        }
    }
    lv_disp_flush_ready(drv);
}

static int fb_open(void)
{
    g_fb_fd = open("/dev/fb0", O_RDWR);
    if (g_fb_fd < 0) { perror("open /dev/fb0"); return -1; }
    struct fb_var_screeninfo vinfo;
    struct fb_fix_screeninfo finfo;
    if (ioctl(g_fb_fd, FBIOGET_VSCREENINFO, &vinfo) || ioctl(g_fb_fd, FBIOGET_FSCREENINFO, &finfo)) {
        perror("fb ioctl");
        return -1;
    }
    size_t len = (size_t)finfo.line_length * vinfo.yres_virtual;
    g_fb = mmap(0, len, PROT_READ | PROT_WRITE, MAP_SHARED, g_fb_fd, 0);
    if (g_fb == MAP_FAILED) { perror("mmap fb"); return -1; }
    g_fb_line = (int)finfo.line_length;
    g_fb_vh = (int)vinfo.yres_virtual;
    printf("fb %ux%u vir=%ux%u bpp=%u line=%u yoffset=%u\n",
           vinfo.xres, vinfo.yres, vinfo.xres_virtual, vinfo.yres_virtual,
           vinfo.bits_per_pixel, finfo.line_length, vinfo.yoffset);
    /* 双缓冲（虚拟 1600 = 2x800）：物理屏显示哪个缓冲由 pan(yoffset) 决定，
       实测正常开机 pan=0（buffer0），charger 模式/某些启动流程 pan=800（buffer1）。
       之前"强制 yoffset=0 + 每 100ms FBIOPUT 压制"与 launcher 互相打架，
       造成闪烁/黑屏，频繁 FBIOPUT 还触发看门狗重启（2026-12-03 实测）。
       正确做法：不碰 yoffset，跟随当前显示缓冲画，物理屏显示的就是我们的画面。
       timer_cover 只做只读跟随（yoffset 变了才换基址重绘），绝不写 FBIOPUT。 */
    g_fb_yoff = (int)vinfo.yoffset;
    g_fb_base = (size_t)g_fb_yoff * (size_t)finfo.line_length;
    return 0;
}

/* ================= 中文字体：stb_truetype + 字形缓存 ================= */
static stbtt_fontinfo g_font;
static const unsigned char *g_ttf;
static size_t g_ttf_len;

static const int FONT_PX[] = { 16, 20, 22, 26, 30, 36 };
enum { F16, F20, F22, F26, F30, F36, FONT_N };
static lv_font_t g_fonts[FONT_N];

/* 字形缓存：直接映射，键 = (字号, 码点)。没有缓存的话每个字每次重画都要重新光栅化，太慢。 */
#define GC_N 1024
#define GC_MAX_W 96
#define GC_MAX_H 96
typedef struct { uint32_t key; int w, h; uint8_t *bmp; } gcache_t;
static gcache_t g_gc[GC_N];

static int font_px(const lv_font_t *f) { return (int)(intptr_t)f->user_data; }

static uint32_t gc_key(int px, uint32_t cp)
{
    uint32_t k = cp * 2654435761u + (uint32_t)px * 40503u;
    k ^= k >> 15;
    return k ? k : 1;
}

static bool xz_glyph_dsc(const lv_font_t *f, lv_font_glyph_dsc_t *o, uint32_t letter, uint32_t next)
{
    int px = font_px(f);
    float scale = stbtt_ScaleForPixelHeight(&g_font, (float)px);
    int ax = 0, x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    stbtt_GetCodepointHMetrics(&g_font, (int)letter, &ax, NULL);
    stbtt_GetCodepointBitmapBox(&g_font, (int)letter, scale, scale, &x0, &y0, &x1, &y1);
    int kern = next ? stbtt_GetCodepointKernAdvance(&g_font, (int)letter, (int)next) : 0;
    o->adv_w = (int)((ax + kern) * scale + 0.5f);
    if (x1 > x0 && y1 > y0) {
        o->box_w = x1 - x0;
        o->box_h = y1 - y0;
        o->ofs_x = x0;
        o->ofs_y = -y1;          /* 位图底边到基线的距离（基线以上为正） */
    } else {
        o->box_w = 0;
        o->box_h = 0;
        o->ofs_x = 0;
        o->ofs_y = 0;
    }
    o->bpp = 8;                 /* 每像素 1 字节 alpha，正是 stb_truetype 的输出 */
    o->is_placeholder = 0;

    if (o->box_w > 0 && o->box_h > 0 && o->box_w <= GC_MAX_W && o->box_h <= GC_MAX_H) {
        uint32_t key = gc_key(px, letter);
        gcache_t *s = &g_gc[key & (GC_N - 1)];
        if (s->key != key || s->w != o->box_w || s->h != o->box_h) {
            int w = o->box_w, h = o->box_h;
            uint8_t *bmp = malloc((size_t)w * h);
            if (!bmp) return true;
            free(s->bmp);
            stbtt_MakeCodepointBitmap(&g_font, bmp, w, h, w, scale, scale, (int)letter);
            s->bmp = bmp;
            s->w = w;
            s->h = h;
            s->key = key;
        }
    }
    return true;
}

static const uint8_t *xz_glyph_bmp(const lv_font_t *f, uint32_t letter)
{
    gcache_t *s = &g_gc[gc_key(font_px(f), letter) & (GC_N - 1)];
    if (s->key == gc_key(font_px(f), letter)) return s->bmp;
    return NULL;
}

static int font_init(void)
{
    int fd = open(FONT_PATH, O_RDONLY);
    if (fd < 0) { perror("open font"); return -1; }
    struct stat st;
    fstat(fd, &st);
    g_ttf_len = (size_t)st.st_size;
    /* 用 mmap 而不是读进内存：字体 1.8MB，这台机器内存很紧 */
    g_ttf = mmap(0, g_ttf_len, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (g_ttf == MAP_FAILED || !stbtt_InitFont(&g_font, g_ttf, 0)) {
        printf("font init failed\n");
        return -1;
    }
    for (int i = 0; i < FONT_N; i++) {
        int asc, desc, gap;
        stbtt_GetFontVMetrics(&g_font, &asc, &desc, &gap);
        float scale = stbtt_ScaleForPixelHeight(&g_font, (float)FONT_PX[i]);
        g_fonts[i].get_glyph_dsc = xz_glyph_dsc;
        g_fonts[i].get_glyph_bitmap = xz_glyph_bmp;
        g_fonts[i].line_height = (lv_coord_t)((asc - desc) * scale + 0.5f);
        g_fonts[i].base_line = (lv_coord_t)(-desc * scale + 0.5f);
        g_fonts[i].user_data = (void *)(intptr_t)FONT_PX[i];
    }
    printf("font ok (%zu bytes)\n", g_ttf_len);
    return 0;
}

/* ================= 触摸 ================= */
static int g_tfd = -1;
static int g_kfd = -1;   /* event0：实体按键（电源/音量等） */
static int g_wakeup_fd = -1;  /* 只写打开 event2，用于定时喂活重置屏保计时器 */
static int s_tid = -1, s_x, s_y, s_fresh;    /* 解析 evdev 事件用 */
static int t_down, t_x, t_y;                 /* 给 LVGL 的状态 */
static int g_drag_x0, g_drag_y0, g_drag_page;   /* 这次按下时的位置和所在的页，用来判断手指往哪个方向拖（循环翻页用） */

/* 原厂 BACKLIGHT_DURATION=30 秒到点会 /etc/backlight.sh close 关背光 → 进屏保/休眠，
   此时 launcher 播休眠动画与 xzui 抢屏 → 闪屏（2026-12-10 实测："屏幕休眠后就会闪"）。
   该值在只读 def_config.bin，cfgtool 改不持久（重启 rc=4 回退）。
   最稳办法：xzui 每 10s 直接写 bl_power=0 / bl_onoff=1 保活背光，launcher 来不及关就亮着，
   休眠动画不触发，屏保不激活。同时写空 EV_SYN 喂 msg_server（双保险）。 */
#define BL_POWER    "/sys/class/backlight/owl_backlight/bl_power"
#define BL_ONOFF    "/sys/class/input/input2/bl_onoff"

static int bl_set(const char *path, const char *val)
{
    int fd = open(path, O_WRONLY);
    if (fd < 0) return -1;
    ssize_t n = write(fd, val, strlen(val));
    close(fd);
    return n > 0 ? 0 : -1;
}

static int g_grabbed;   /* xzui 是否已 EVIOCGRAB event2 */

/* ================= 息屏 =================
 * 平时屏幕一直亮着，和原来完全一样。只有在设置页选了息屏时间，或者按了"息屏"之后，背光才由 xzui 关掉。
 * 关背光的写法和原厂的 /etc/backlight.sh 相同（背光节点和按键背光节点各写一次）。
 * 原厂系统的待机、屏保计时仍然由原来的保活办法压住，这里没有改它。
 * 息屏期间触摸屏和按键仍然由 xzui 读取：第一下触摸只用来点亮屏幕，不会点到屏幕上的东西；
 * 按键会先点亮屏幕，再照常处理。 */
#define PREFS_PATH "/var/upgrade/xzui_prefs"    /* 息屏时间和屏幕亮度保存在这里，不改 xzui.conf */
#define BRIGHT_NODE "/sys/class/backlight/owl_backlight/brightness"   /* 亮度，范围 0 到 900 */
static int g_screen_off;                 /* 1：背光被 xzui 关掉了 */
static int g_scr_sec;                    /* 息屏时间（秒），0 表示常亮 */
static int g_bright;                     /* 屏幕亮度的目标值；0 表示没有选过，这时不去改动系统的亮度 */
static int g_loud;                       /* 大音量模式是否打开（见"设置"一节） */
static int g_led;                        /* 呼吸灯是否打开 */
static uint32_t g_act_ms;                /* 最近一次操作的时间 */

static void screen_backlight(int on)
{
    if (on) { bl_set(BL_POWER, "0"); bl_set(BL_ONOFF, "1"); bright_apply(); }
    else { bl_set(BL_POWER, "1"); bl_set(BL_ONOFF, "0"); }
    g_screen_off = !on;
    printf("screen %s\n", on ? "on" : "off");
}

/* ================= 屏幕亮度 =================
 * 只有在设置页选过亮度之后（g_bright 不为 0），xzui 才去管亮度；没有选过时，亮度由系统自己决定。
 * 小智在每次对话结束时会把自己的亮度写进去，所以对话结束时、以及之后每隔一段时间，
 * 都要把亮度改回选定的档位。屏幕息屏期间不写。 */
static void bright_apply(void)
{
    if (g_bright <= 0 || g_screen_off) return;
    int cur = -1;
    FILE *f = fopen(BRIGHT_NODE, "r");
    if (f) {
        if (fscanf(f, "%d", &cur) != 1) cur = -1;
        fclose(f);
    }
    if (cur == g_bright) return;                     /* 已经是这个亮度，不用写 */
    f = fopen(BRIGHT_NODE, "w");
    if (f) {
        fprintf(f, "%d", g_bright);
        fclose(f);
    }
}

/* 读取保存的设置。没有设置文件时，息屏时间是常亮，亮度没有选过 */
static void prefs_load(void)
{
    g_scr_sec = 0;
    g_bright = 0;
    g_loud = 0;
    g_led = 0;
    FILE *f = fopen(PREFS_PATH, "r");
    char ln[64];
    int v;
    if (!f) return;
    while (fgets(ln, sizeof(ln), f)) {
        if (sscanf(ln, "screen_off=%d", &v) == 1 && v >= 0 && v <= 3600) g_scr_sec = v;
        else if (sscanf(ln, "brightness=%d", &v) == 1 && v >= 0 && v <= 900) g_bright = v;
        else if (sscanf(ln, "loud=%d", &v) == 1) g_loud = v != 0;
        else if (sscanf(ln, "led=%d", &v) == 1) g_led = v != 0;
    }
    fclose(f);
}

/* 保存设置。先写到临时文件再改名：万一写到一半断电，原来的设置还是好的 */
static void prefs_save(void)
{
    char tmp[80];
    snprintf(tmp, sizeof(tmp), "%s.tmp", PREFS_PATH);
    FILE *f = fopen(tmp, "w");
    if (!f) { printf("prefs: cannot write %s\n", tmp); return; }
    fprintf(f, "screen_off=%d\nbrightness=%d\nloud=%d\nled=%d\n", g_scr_sec, g_bright, g_loud, g_led);
    fclose(f);
    if (rename(tmp, PREFS_PATH) != 0) printf("prefs: rename failed errno=%d\n", errno);
    sync();
}

/* ================= 让屏：小智对话期间把屏幕让给原厂对话界面 =================
 * 小智(sair)一被唤醒就广播 MSG_SAIR_AWAKE，原厂 launcher 随即进入它自己的对话场景，并逐帧
 * 双缓冲翻页（pan 在 0 和 800 之间每帧翻转）。xzui 要是继续往两个缓冲里画自己的界面，就会和
 * launcher 的帧交替上屏——原厂对话界面和 xzui 来回闪（2026-12-19 设备 .60 实测）。
 * 所以：对话期间 xzui 一个像素都不写，并解除触摸独占，让原厂对话界面原样工作；
 * 对话结束（或对话中按主页/返回键结束对话）后，等 launcher 翻页停稳，再重新接管屏幕。 */
static int g_sess_active;           /* 小智日志显示正在对话（连接中/聆听/说话） */
static uint32_t g_yield_ms;         /* 开始让屏的时刻 */
static uint32_t g_ungrab_ms;        /* 到这个时刻解除触摸独占 */
static uint32_t g_quiet_ms;         /* 从这一刻起小智不在对话中（0=还在对话） */
static uint32_t g_abort_ms;         /* 让屏期间请求结束对话的时刻（0=没有请求） */
static unsigned g_y_pan;            /* 让屏期间看到的翻页位置 */
static int g_y_pan_cnt;             /* 翻页位置连续不变的次数 */
#define YIELD_QUIET_MS   500        /* 小智回到空闲后至少等这么久 */
#define YIELD_PAN_STABLE 7          /* 翻页位置连续 7 次(350ms)不变，才算原厂动画播完 */
#define YIELD_MAX_WAIT_MS 5000      /* 小智回到空闲后最多等这么久，到时不管原厂画面停没停都接管 */
#define YIELD_ABORT_MS   2500       /* 请求结束对话后这么久还没回到空闲，就不再等，直接接管 */
#define YIELD_SELF_WAKE_MS 2000     /* 按对话键唤醒后，小智最迟这么久还没开始对话就收回画面 */
#define YIELD_WAKE_FALLBACK_MS 600  /* 按对话键后这么久小智还没开始对话，就用备用办法再唤醒一次 */
static int g_self_wake;                /* 刚按了对话键、正在等小智开始对话 */
static int g_wake_fb;                  /* 这次唤醒已经用过备用办法 */

static void touch_grab(int on)
{
    if (g_tfd < 0) return;
    if (ioctl(g_tfd, EVIOCGRAB, (void *)(intptr_t)(on ? 1 : 0)) == 0) {
        g_grabbed = on;
        printf("touch %s\n", on ? "grabbed" : "ungrabbed");
    } else printf("touch %s failed errno=%d\n", on ? "grab" : "ungrab", errno);
}

/* 让小智开始一次对话的备用办法：往命令文件里写一条唤醒命令，小智会每隔 1 秒多来看一次这个文件。
 * 现在按对话键是直接请原厂对话界面出场（它自己会唤醒小智，快 1 秒多），
 * 只有对话界面出了问题、小智迟迟没有开始对话时才用这个办法补一次。 */
static void wake_by_cmd_file(void)
{
    int wf = open("/tmp/sair_cmd.json", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    const char *cmd = "{\"cmd\":\"wakeup\"}";
    if (wf >= 0) { (void)!write(wf, cmd, strlen(cmd)); close(wf); }
}

static void mod_ensure(void);       /* 让占位模块在 launcher 里运行（定义在后面） */
static int mod_loaded(const char *name);   /* 名为 name 的模块是否正在 launcher 里运行 */
static void mod_request(void);      /* 请求运行占位模块 */
static int g_mod_on;                /* 本次开机是否使用占位模块（定义在后面） */

static void yield_end(void)
{
    if (!g_yield) return;
    g_yield = 0;
    g_abort_ms = 0;
    g_self_wake = 0;
    touch_grab(1);
    {   /* 先把上一帧直接拷回去，立刻盖住原厂桌面；随后 LVGL 再整屏重画一遍 */
        lv_area_t a = { 0, 0, SCR_W - 1, SCR_H - 1 };
        snap_show(g_fb + g_fb_base, g_fb_line, &a);
    }
    lv_obj_invalidate(lv_scr_act());
    printf("screen resumed (%u ms after idle)\n", g_quiet_ms ? (unsigned)(now_ms() - g_quiet_ms) : 0);
    g_act_ms = now_ms();                 /* 从回到 xzui 的这一刻起重新计算息屏时间 */
    bright_apply();                      /* 小智会在对话结束时改动亮度，这里马上改回来 */
    mod_ensure();                      /* 对话结束了，让 launcher 回到"不重画"的状态 */
}

/* ================= 原厂设置 =================
 * 原厂的设置界面是一个应用模块（名字是 setting）。请系统运行它期间，xzui 让出屏幕，和对话时一样；
 * 模块退出后（在原厂设置里点了退出，或者按了主页键），xzui 再收回屏幕。 */
#define XZSTOCK_SETTING "setting"
static int g_stock;                      /* 1：原厂设置打开期间，等它退出 */
static uint32_t g_stock_seen_ms;         /* 最近一次看到它还在运行的时间；0 表示发出请求后还没有看到它 */

static void stock_setting_open(void)
{
    if (g_yield) return;
    if (g_stub) return;                    /* 替身模式下原厂的设置界面不能再运行 */
    g_stock = 1;
    g_stock_seen_ms = 0;
    yield_begin(0);
    if (xz_mq_send("manager", 0x20, XZSTOCK_SETTING) != 0) {
        printf("stock setting request failed errno=%d\n", errno);
        g_stock = 0;                     /* 请求没有发出去：按"没有开始对话"处理，屏幕很快会收回 */
    }
}

/* delay_ungrab_ms：过这么久才解除触摸独占。用主页键唤醒时要晚一点，
 * 让这次按键的松开事件也被 xzui 收走，不漏给 launcher。 */
static void yield_begin(uint32_t delay_ungrab_ms)
{
    if (g_yield) return;
    g_yield = 1;
    g_yield_ms = now_ms();
    if (g_screen_off) screen_backlight(1);      /* 原厂界面要显示出来，屏幕必须是亮着的 */
    g_quiet_ms = 0;
    g_abort_ms = 0;
    g_y_pan = 0xFFFFFFFF;
    g_y_pan_cnt = 0;
    g_wake_fb = 0;
    g_ungrab_ms = g_yield_ms + delay_ungrab_ms;
    if (!delay_ungrab_ms) touch_grab(0);
    t_down = 0;
    printf("screen yielded to stock dialog (t=%u)\n", g_yield_ms);
}

/* 让屏期间每 50ms 调一次：按时解除触摸独占；判断原厂界面是否停稳、可以接管了 */
static void yield_poll(void)
{
    uint32_t now = now_ms();
    if (g_grabbed && (int32_t)(now - g_ungrab_ms) >= 0) touch_grab(0);
    if (g_abort_ms && (uint32_t)(now - g_abort_ms) >= YIELD_ABORT_MS) {
        g_sess_active = 0;              /* 小智没有响应结束请求：不再等它 */
        g_abort_ms = 0;
    }
    /* 按对话键后过了 600 毫秒小智还没开始对话：用备用办法再唤醒一次 */
    if (g_self_wake && !g_sess_active && !g_wake_fb && (uint32_t)(now - g_yield_ms) >= YIELD_WAKE_FALLBACK_MS) {
        g_wake_fb = 1;
        wake_by_cmd_file();
    }
    struct fb_var_screeninfo v;
    unsigned y = 0xFFFFFFFF;
    if (g_fb_fd >= 0 && ioctl(g_fb_fd, FBIOGET_VSCREENINFO, &v) == 0) y = v.yoffset;
    if (y == g_y_pan) g_y_pan_cnt++;
    else { g_y_pan = y; g_y_pan_cnt = 0; }
    /* 打开原厂设置期间：设置界面还在运行就一直等；它退出 1 秒后收回屏幕。
       请求发出 4 秒还没有见到它运行，说明没有启动成功，也收回屏幕。
       等待期间如果小智开始了对话，交给下面对话结束的逻辑处理，这里不收回屏幕 */
    if (g_stock && !g_sess_active) {
        if (mod_loaded(XZSTOCK_SETTING)) g_stock_seen_ms = now;
        if ((g_stock_seen_ms && now - g_stock_seen_ms >= 1000) ||
            (!g_stock_seen_ms && now - g_yield_ms >= 4000)) {
            printf("stock setting closed\n");
            g_stock = 0;
            yield_end();
        }
        return;
    }
    if (!g_sess_active) {
        if (!g_quiet_ms) g_quiet_ms = now;   /* 小智还没进入对话（或刚请求结束又没响应）：从现在起等 */
        /* 按对话键唤醒时小智有时要 1 秒多才开始对话，多等一会儿，免得画面先收回再让出去 */
        uint32_t quiet_need = g_self_wake ? YIELD_SELF_WAKE_MS : YIELD_QUIET_MS;
        uint32_t quiet = now - g_quiet_ms;
        int settled = g_y_pan_cnt >= YIELD_PAN_STABLE;
        if (quiet >= YIELD_MAX_WAIT_MS) settled = 1;
        /* 原厂对话界面已经退出，画面却还在翻页：翻页的是别的原厂画面（插着 USB 时，对话界面退出后
         * 原厂会接着显示 USB 连接画面），它不会自己停（2026-12-19 设备 .60 实测：等它自己退出要
         * 3 到 12 秒）。请回占位模块，等画面停稳再接管。用不了占位模块时直接接管（备用的补帧
         * 办法本来就能边翻页边盖） */
        if (quiet >= quiet_need && !settled && !mod_loaded("wiki")) {
            if (g_mod_on) mod_request();
            else settled = 1;
        }
        if (quiet >= quiet_need && settled) yield_end();
    }
}

/* ================= 独立图层：让原厂 launcher 停止重画 =================
 * 上面"翻页后补帧"的办法只能把原厂画面的露出压到几毫秒。更干净的做法是让 launcher 根本不重画：
 * launcher 只有在自己的主循环里运行时才重画桌面（或 USB 连接画面）。它运行一个"应用模块"期间，
 * 主循环停在模块的 main 里，什么都不画。
 * 所以准备一个什么都不画的占位模块（src/xzmod/xzmod.c 编译成 /var/upgrade/videochat.so），
 * 由 xzui 请求 launcher 去运行它。它借用了原厂 videochat 模块的名字：manager 只接受
 * /usr/lib 里已有的模块名，而 launcher 加载时用的是相对名，/var/upgrade 又在库搜索路径的
 * 最前面，所以 /var/upgrade/videochat.so 会顶替原厂的那个，不用改只读分区。
 *
 * 请求格式（对 libapplib.so::send_async_msg 的静态分析，2026-12-19 设备 .60 实测可用）：
 *   往 POSIX 消息队列 /manager_mq 写 0x450 字节，优先级 0：
 *     [0x48 字节全零][u32 type=0x20][u8 data[0x400]：开头是模块命令行][u32 发送方 pid]
 *   manager 确认 /usr/lib/<模块名>.so 存在后，记下"下一个要运行的模块"；如果有模块正在运行，
 *   就让它退出，然后 launcher 接着运行下一个。
 *
 * 小智对话用原厂界面：原厂对话动画本身也是一个模块（wiki SAY_HI），平时由 launcher 的桌面在
 * 收到唤醒广播时启动。占位模块运行期间 launcher 的桌面处理不到那条广播，所以改由 xzui 在对话
 * 开始时立刻请求启动 wiki SAY_HI（晚了这个模块会很快自己退出），对话结束后再请求回占位模块。
 * 注意不能借用 wiki 这个名字——那样会顶替掉原厂对话动画本身。 */
#define XZMOD_FILE  "/var/upgrade/videochat.so"   /* 占位模块 */
#define XZMOD_NAME  "videochat"                   /* 借用的原厂模块名 */
#define XZMOD_ANIM  "wiki SAY_HI"                 /* 原厂对话动画模块 */
#define XZMOD_REQ_GAP_MS 2000                     /* 两次请求之间至少隔这么久 */
static int g_mod_on;                 /* 本次开机是否使用这个办法 */
static int g_mod_good;               /* 占位模块已经连续运行满 10 秒（说明在这台机器上可用） */
static int g_mod_req_n;              /* 本次开机一共发了几次请求 */
static uint32_t g_mod_req_ms;        /* 上一次发请求的时刻 */
static uint32_t g_mod_since;         /* 占位模块这一轮从何时开始运行 */
static pid_t g_mod_lpid = -1;        /* launcher 的进程号 */

/* 往 /<dest>_mq 发一条消息（格式见上） */
static int xz_mq_send(const char *dest, uint32_t type, const char *text)
{
    char qname[48];
    unsigned char buf[0x450];
    uint32_t pid = (uint32_t)getpid();
    memset(buf, 0, sizeof(buf));
    memcpy(buf + 0x48, &type, 4);
    snprintf((char *)buf + 0x4c, 0x400, "%s", text);
    memcpy(buf + 0x44c, &pid, 4);
    snprintf(qname, sizeof(qname), "/%s_mq", dest);
    mqd_t m = mq_open(qname, O_WRONLY | O_NONBLOCK);
    if (m == (mqd_t)-1) return -1;
    int r = mq_send(m, (char *)buf, sizeof(buf), 0);
    int e = errno;
    mq_close(m);
    errno = e;
    return r ? -1 : 0;
}

static pid_t launcher_pid(void)
{
    char p[48], name[32];
    if (g_mod_lpid > 0) {                           /* 上次找到的进程还在不在 */
        snprintf(p, sizeof(p), "/proc/%d/comm", (int)g_mod_lpid);
        FILE *f = fopen(p, "r");
        if (f) {
            int ok = fgets(name, sizeof(name), f) != NULL && !strcmp(name, "launcher\n");
            fclose(f);
            if (ok) return g_mod_lpid;
        }
    }
    g_mod_lpid = -1;
    DIR *d = opendir("/proc");
    if (!d) return -1;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        snprintf(p, sizeof(p), "/proc/%s/comm", e->d_name);
        FILE *f = fopen(p, "r");
        if (!f) continue;
        int ok = fgets(name, sizeof(name), f) != NULL && !strcmp(name, "launcher\n");
        fclose(f);
        if (ok) { g_mod_lpid = atoi(e->d_name); break; }
    }
    closedir(d);
    return g_mod_lpid;
}

/* ================= 替身模式 =================
 * /var/upgrade/xzstub 是一个顶替原厂桌面的替身程序（开机时由包装脚本挂载到 /usr/bin/launcher 的位置）。
 * 替身模式下原厂桌面不再运行，屏幕完全由 xzui 负责：
 *   不再需要占位模块，也不需要在对话时让屏；对话界面由 xzui 自己绘制（见"对话"一节）；
 *   开屏要由 xzui 自己来做（只往帧缓存写数据，屏幕不会更新）。
 * 判断办法：launcher 进程运行的程序和 /var/upgrade/xzstub 是不是同一个文件（比较设备号和 inode）。 */
#define XZSTUB_FILE "/var/upgrade/xzstub"

static int launcher_is_stub(void)
{
    pid_t pid = launcher_pid();
    char p[48];
    struct stat a, b;
    if (pid <= 0) return 0;
    snprintf(p, sizeof(p), "/proc/%d/exe", (int)pid);
    if (stat(p, &a) != 0 || stat(XZSTUB_FILE, &b) != 0) return 0;
    return a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

/* 替身模式下接管屏幕，让屏幕显示帧缓存（xzui 画在第 0 个缓冲里）。
 * 开机画面是启动程序放在另一块内存里显示的。原厂桌面运行时，它每一帧都在两个缓冲之间切换，
 * 帧缓存驱动就是在"切换缓冲"时放弃开机画面的（2026-12-20 从设备内核的 owl_fb_pan_display 读到的逻辑）：
 *   每次切换到一个不同的缓冲，驱动先看内核的全局变量 memory_free_skip_frames：
 *   它大于 0 就减 1，减完还大于 0 就先不释放；减到 0 时才释放开机画面，
 *   并在内核日志里打印 "Freeing fb_logo memory"。
 * 这个变量是内核里多个模块共用的，开机时的值每次都不一样（实测从几次到六十次左右）。
 * 所以这里反复切换缓冲，直到内核日志里出现这条记录为止，最多切换 FB_TAKEOVER_TRIES 轮。
 * 原厂桌面运行时不能这样做（它会和原厂桌面互相争抢），所以只在替身模式下调用 */
#define FB_TAKEOVER_TRIES 150     /* 最多切换多少轮（每轮切换两次） */
#define FB_TAKEOVER_GAP_US 5000   /* 每轮之后稍等一会儿，把处理器让给别的程序 */
#define FB_TAKEOVER_FALLBACK 40   /* 读不到内核日志时，固定切换这么多轮 */

/* 开机画面是否已经被放弃。
   驱动放弃开机画面时，会把内核变量 fb_logo_base 后面第 8 个字节设为 1。
   这里按名字在 /proc/kallsyms 里找到 fb_logo_base 的地址，再用 /dev/mem 读出这个标志。
   返回 1 表示已经放弃，0 表示还没有，-1 表示读不到（找不到符号，或者打不开 /dev/mem） */
#define KERNEL_BASE 0xc0000000u       /* 内核虚拟地址减去它就是物理地址 */
static int logo_freed(void)
{
    static unsigned long addr;
    if (!addr) {
        FILE *f = fopen("/proc/kallsyms", "r");
        if (!f) return -1;
        char ln[256], name[256];
        while (fgets(ln, sizeof(ln), f)) {
            if (sscanf(ln, "%lx %*c %255s", &addr, name) == 2 && !strcmp(name, "fb_logo_base")) break;
            addr = 0;
        }
        fclose(f);
        if (!addr) return -1;
    }
    unsigned char flag = 0;
    int fd = open("/dev/mem", O_RDONLY | O_SYNC);
    if (fd < 0) return -1;
    ssize_t n = pread(fd, &flag, 1, (off_t)(addr - KERNEL_BASE + 8));
    close(fd);
    return n == 1 ? flag : -1;
}

static void fb_takeover(void)
{
    struct fb_var_screeninfo v;
    int r1 = ioctl(g_fb_fd, 0x4611, 0);                /* 开屏（FBIOBLANK，0 表示点亮） */
    int rounds = 0, freed = logo_freed();
    if (freed != 1 && ioctl(g_fb_fd, FBIOGET_VSCREENINFO, &v) == 0) {
        size_t page = (size_t)g_fb_line * SCR_W;          /* 一个缓冲的字节数：帧缓存是竖向存放的，共 800 行，每行 g_fb_line 字节 */
        if (g_fb_vh >= 2 * SCR_W && page) {               /* 先把两个缓冲都清成黑色，切换时不会露出残缺的画面 */
            uint16_t *t = mmap(0, page * 2, PROT_READ | PROT_WRITE, MAP_SHARED, g_fb_fd, 0);
            if (t != MAP_FAILED) {
                memset(t, 0, page * 2);
                munmap(t, page * 2);
            }
        }
        unsigned other = v.yoffset == 0 ? v.yres_virtual - v.yres : 0;   /* 另一个缓冲的起始行 */
        v.xoffset = 0;
        while (rounds < FB_TAKEOVER_TRIES) {
            v.yoffset = other;
            if (ioctl(g_fb_fd, FBIOPAN_DISPLAY, &v) != 0) break;        /* 显示另一个缓冲 */
            v.yoffset = 0;
            if (ioctl(g_fb_fd, FBIOPAN_DISPLAY, &v) != 0) break;        /* 再切回第 0 个缓冲 */
            rounds++;
            freed = logo_freed();
            if (freed > 0 || (freed < 0 && rounds >= FB_TAKEOVER_FALLBACK)) break;
            usleep(FB_TAKEOVER_GAP_US);
        }
    }
    if (freed == 1) {                                   /* 让屏幕显示第 0 个缓冲（xzui 画在这个缓冲里） */
        if (ioctl(g_fb_fd, FBIOGET_VSCREENINFO, &v) == 0 && (v.xoffset != 0 || v.yoffset != 0)) {
            v.xoffset = 0;
            v.yoffset = 0;
            ioctl(g_fb_fd, FBIOPAN_DISPLAY, &v);
        }
    }
    g_fb_yoff = 0;
    g_fb_base = 0;
    printf("stub mode: screen taken over (lcd=%d rounds=%d logo_freed=%d)\n", r1, rounds, freed);
}

/* 名为 name 的模块此刻是否正在 launcher 进程里运行（看 launcher 加载的库里有没有 /name.so） */
static int mod_loaded(const char *name)
{
    pid_t pid = launcher_pid();
    if (pid <= 0) return 0;
    char p[40], pat[48];
    snprintf(p, sizeof(p), "/proc/%d/maps", (int)pid);
    snprintf(pat, sizeof(pat), "/%s.so", name);
    FILE *f = fopen(p, "r");
    if (!f) return 0;
    char ln[256];
    int found = 0;
    while (!found && fgets(ln, sizeof(ln), f)) found = strstr(ln, pat) != NULL;
    fclose(f);
    return found;
}

/* 占位模块此刻是否正在 launcher 进程里运行 */
static int mod_active(void)
{
    return mod_loaded(XZMOD_NAME);
}

/* 确保占位模块在运行：不在就发一次请求（调用方保证现在没在对话中） */
static void mod_ensure(void)
{
    if (g_stub || !g_mod_on || g_yield) return;    /* 替身模式下原厂桌面不运行，不需要占位模块 */
    uint32_t now = now_ms();
    if (mod_active()) {
        if (!g_mod_since) g_mod_since = now;
        else if (!g_mod_good && now - g_mod_since >= 10000) g_mod_good = 1;
        return;
    }
    g_mod_since = 0;
    if (g_mod_req_ms && now - g_mod_req_ms < XZMOD_REQ_GAP_MS) return;
    if (!g_mod_good && g_mod_req_n >= 6) {          /* 请求了几次都待不住：本次开机不再用它，退回"翻页后补帧" */
        g_mod_on = 0;
        printf("module mode off: placeholder module did not stay running\n");
        return;
    }
    mod_request();
}

/* 请求运行占位模块。两次请求之间至少隔 XZMOD_REQ_GAP_MS */
static void mod_request(void)
{
    uint32_t now = now_ms();
    if (g_mod_req_ms && now - g_mod_req_ms < XZMOD_REQ_GAP_MS) return;
    g_mod_req_ms = now;
    g_mod_req_n++;
    if (xz_mq_send("manager", 0x20, XZMOD_NAME) != 0) printf("module launch request failed errno=%d\n", errno);
}

/* 对话开始：让原厂对话动画接管（它也是一个模块，manager 会让占位模块退出、接着运行它）。
 * 原厂对话动画已经在运行时就不再请求，否则它会被重新启动一次 */
static void mod_anim(void)
{
    if (g_stub || !g_mod_on) return;
    if (mod_loaded("wiki")) return;
    if (xz_mq_send("manager", 0x20, XZMOD_ANIM) != 0) printf("dialog animation request failed errno=%d\n", errno);
}

static void timer_keepalive(lv_timer_t *t)
{
    LV_UNUSED(t);
    /* 0) 息屏：选了息屏时间后，超过这么久没有操作（并且不在对话或原厂界面里）就关掉背光 */
    if (!g_screen_off && g_scr_sec > 0 && !g_yield && !g_sess_active &&
        (uint32_t)(now_ms() - g_act_ms) >= (uint32_t)g_scr_sec * 1000)
        screen_backlight(0);                 /* 对话中不息屏（对话中 g_yield 为 1，或者处在替身模式的对话页） */
    /* 1) 保活背光：屏幕应该亮着的时候，强制保持常亮，阻止原厂的休眠/屏保。息屏期间不写 */
    if (!g_screen_off) {
        if (bl_set(BL_POWER, "0") != 0 || bl_set(BL_ONOFF, "1") != 0) {
            /* 写失败一次不致命，下一轮再试 */
        }
        bright_apply();                 /* 屏幕亮着的时候，保证亮度是选定的档位 */
    }
    /* 2) 喂 msg_server：空 EV_SYN 重置屏保计时（不 grab 时用；grab 时停写避免污染自己） */
    if (!g_grabbed && g_wakeup_fd >= 0) {
        struct input_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.type = EV_SYN;
        ev.code = SYN_REPORT;
        ev.value = 0;
        if (write(g_wakeup_fd, &ev, sizeof(ev)) != (ssize_t)sizeof(ev)) {
            close(g_wakeup_fd);
            g_wakeup_fd = -1;
        }
    }
}

/* ================= 按键 =================
 * 这台机器的 5 个按键都从触摸屏接口 /dev/input/event2 上报。按键码是 2026-12-19 在设备 .60 上
 * 根据实际按压时的日志核对的：
 *   167 = 顶部的独立对话键   102 = 主页键   30 = 返回键   115 = 音量加   114 = 音量减
 * （音量键实测与标准相反：按"+"上报 115。）
 * 分工：
 *   对话键：空闲时按下唤醒小智，随后用原厂的对话界面。
 *   返回键：返回上一级——关掉智能家居的设备控制面板、从飞牛详情页回到总览；对话中按下退出对话回到 xzui。
 *   主页键：回到 xzui 第一屏的最上方；对话中按下结束对话并回到 xzui。
 *   音量加/减：调音量，按下时弹出音量条。
 * 触摸屏被 xzui 独占（EVIOCGRAB），所以原厂系统收不到这些按键，都由这里处理；
 * 对话期间 xzui 会解除独占，那时按键由原厂对话界面处理，xzui 只拦下主页键和返回键。 */
static void handle_key(int code, int value)
{
    int home = code == 102, back = code == 30, wake = code == 167;
    g_act_ms = now_ms();
    if (g_screen_off) screen_backlight(1);       /* 息屏时按了任意键：先点亮屏幕，再照常处理这个键 */
    if (g_yield) {
        if (g_stock) return;                     /* 原厂设置界面打开期间，按键全部交给原厂界面 */
        /* 对话中：主页键、返回键都退出对话并回到 xzui；其余按键（音量等）交给原厂界面 */
        if (home || back) {
            xz_local_post("/api/assistant/abort");
            g_abort_ms = now_ms();
            printf("[KEY] %s -> end dialog\n", home ? "HOME" : "BACK");
        }
        return;
    }
    /* 替身模式：对话界面是 xzui 自己画的，按键始终由 xzui 处理。对话中按主页键或返回键 = 结束对话 */
    if (g_stub && g_sess_active && (home || back)) {
        xz_local_post("/api/assistant/abort");
        printf("[KEY] %s -> end dialog\n", home ? "HOME" : "BACK");
    }
    if (code == 115) vol_step(+1);            /* value 为 2 表示长按连发，音量键照常处理 */
    else if (code == 114) vol_step(-1);
    else if (wake) { if (value == 1) handle_wake_key(); }   /* 对话键只认"按下"这一下 */
    else if (home) handle_home_key();
    else if (back) handle_back_key();
}

static void touch_poll(void)
{
    struct input_event ev;
    /* event0：电源键（按键码 116）。只记录，不处理：长按的关机/待机仍由原厂系统负责 */
    while (g_kfd >= 0 && read(g_kfd, &ev, sizeof(ev)) == sizeof(ev)) {
        if (ev.type == EV_KEY) {
            printf("[KEY0] code=%d value=%d\n", ev.code, ev.value);
            if (ev.value >= 1 && g_screen_off) screen_backlight(1);    /* 息屏时按电源键也能点亮屏幕 */
        }
    }
    /* event2：触摸屏。除了触摸坐标，机器上的 5 个按键也都从这里上报（按键码见 handle_key） */
    while (read(g_tfd, &ev, sizeof(ev)) == sizeof(ev)) {
        if (ev.type == EV_KEY) {
            printf("[KEY2] code=%d value=%d\n", ev.code, ev.value);
            if (ev.value >= 1) handle_key(ev.code, ev.value);
        }
        if (ev.type == EV_ABS) {
            g_act_ms = now_ms();               /* 有触摸就算一次操作，息屏时间从这里重新计算 */
            if (g_yield) continue;       /* 让屏期间触摸归原厂界面，不喂给自己的控件 */
            if (ev.code == ABS_MT_POSITION_X) s_x = ev.value;
            else if (ev.code == ABS_MT_POSITION_Y) s_y = ev.value;
            else if (ev.code == ABS_MT_TRACKING_ID) {
                if (ev.value >= 0 && s_tid < 0) {
                    if (g_screen_off) screen_backlight(1);        /* 息屏时的第一下触摸只用来点亮屏幕 */
                    else { s_tid = ev.value; s_fresh = 1; }
                }
                else if (ev.value < 0 && s_tid >= 0) s_tid = -1;
            }
        } else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
            /* 跟踪号事件先于坐标事件到，所以等这一组坐标到齐（SYN）才算按下 */
            if (s_tid >= 0) {
                t_x = s_x;
                t_y = s_y;
                t_down = 1;
                s_fresh = 0;
            }
        }
    }
    if (s_tid < 0) t_down = 0;
}

static void indev_read(lv_indev_drv_t *drv, lv_indev_data_t *data)
{
    LV_UNUSED(drv);
    /* 很快的点按（按下的 read 还没来得及报就松开了）也要报一次按下，否则会丢点击 */
    if (t_down) {
        data->state = LV_INDEV_STATE_PRESSED;
        data->point.x = t_x < 0 ? 0 : (t_x >= SCR_W ? SCR_W - 1 : t_x);
        data->point.y = t_y < 0 ? 0 : (t_y >= SCR_H ? SCR_H - 1 : t_y);
    } else {
        data->state = LV_INDEV_STATE_RELEASED;
    }
}

/* ================= 系统信息（WiFi / 电量） ================= */
static int g_wifi_q = 92, g_wifi_ok, g_batt = -1, g_batt_chg;

static void read_sysinfo(void)
{
    g_wifi_ok = 0;
    FILE *f = fopen("/proc/net/wireless", "r");
    if (f) {
        char ln[256];
        int lineno = 0;
        while (fgets(ln, sizeof(ln), f)) {
            if (lineno++ < 2) continue;      /* 表头两行 */
            char iface[32];
            float q = 0;
            if (sscanf(ln, "%31[^:]: %*s %f", iface, &q) >= 2) { g_wifi_q = (int)(q + 0.5f); g_wifi_ok = 1; }
        }
        fclose(f);
    }
    g_batt = -1; g_batt_chg = 0;
    f = fopen("/sys/class/power_supply/battery/capacity", "r");
    if (f) { if (fscanf(f, "%d", &g_batt) != 1) g_batt = -1; fclose(f); }
    /* 这台机器插着电时内核 status 经常是 "Not charging"，不能只看它；
       同时看充电电流（微安，放电为负）。实测插电时约 60000~470000。 */
    int cur = 0;
    f = fopen("/sys/class/power_supply/battery/current_now", "r");
    if (f) { if (fscanf(f, "%d", &cur) != 1) cur = 0; fclose(f); }
    g_batt_chg = (cur > 20000);
    f = fopen("/sys/class/power_supply/battery/status", "r");
    if (f) {
        char st[32] = "";
        if (fscanf(f, "%31s", st) == 1 && (!strncmp(st, "Charg", 5) || !strncmp(st, "Full", 4))) g_batt_chg = 1;
        fclose(f);
    }
}

/* ================= 小工具 ================= */
/* 设置底色。C_PANEL 和 C_ON_BG 表示"玻璃卡片"：底色是半透明的白色或绿色，能透出后面的黑色背景和光晕，
   看起来像一块淡淡的磨砂玻璃；其余颜色照实心填满。bg 为 0 表示没有底色（透明） */
static void obj_set_bg(lv_obj_t *o, uint32_t bg)
{
    if (bg == C_PANEL) {
        lv_obj_set_style_bg_color(o, C(0xFFFFFF), 0);
        lv_obj_set_style_bg_opa(o, LV_OPA_10, 0);
    } else if (bg == C_ON_BG) {
        lv_obj_set_style_bg_color(o, C(C_ON_BD), 0);
        lv_obj_set_style_bg_opa(o, LV_OPA_20, 0);
    } else {
        lv_obj_set_style_bg_color(o, C(bg), 0);
        lv_obj_set_style_bg_opa(o, bg ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    }
}

/* 浮在内容上面的玻璃层（音量条、控制面板、对话框）：很深的半透明底，加一圈淡淡的白色细边线 */
static void obj_set_glass(lv_obj_t *o)
{
    lv_obj_set_style_bg_color(o, C(C_GLASS), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_90, 0);
    lv_obj_set_style_border_width(o, 1, 0);
    lv_obj_set_style_border_color(o, C(C_GLASS_BD), 0);
    lv_obj_set_style_border_opa(o, LV_OPA_60, 0);
}

static lv_obj_t *box_new(lv_obj_t *parent, int x, int y, int w, int h, uint32_t bg, int radius);


/* 去掉主题自带样式（特别是阴影：阴影很耗 CPU）的空容器。bg 为 0 表示背景透明；C_PANEL 是玻璃卡片 */
static lv_obj_t *box_new(lv_obj_t *parent, int x, int y, int w, int h, uint32_t bg, int radius)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    obj_set_bg(o, bg);
    lv_obj_set_style_radius(o, radius, 0);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

static lv_obj_t *label_new(lv_obj_t *parent, int x, int y, int w, int font, uint32_t color,
                           lv_text_align_t align, const char *text)
{
    lv_obj_t *l = lv_label_create(parent);
    if (w > 0) {
        lv_obj_set_width(l, w);
        lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    } else {
        lv_label_set_long_mode(l, LV_LABEL_LONG_CLIP);
    }
    lv_obj_set_pos(l, x, y);
    lv_obj_set_style_text_font(l, &g_fonts[font], 0);
    lv_obj_set_style_text_color(l, C(color), 0);
    lv_obj_set_style_text_align(l, align, 0);
    if (text) lv_label_set_text(l, text);
    return l;
}

/* 文字没变就不重设（重设会让 LVGL 重新排版重画） */
static void label_set(lv_obj_t *l, const char *text)
{
    if (!l) return;      /* 标签还没建出来（页面要等第一次 HA 同步才搭） */
    if (strcmp(lv_label_get_text(l), text) != 0) lv_label_set_text(l, text);
}

enum {
    BTN_CLOSE = 0, BTN_POWER, BTN_TEMP_DOWN, BTN_TEMP_UP,
    BTN_MODE_BASE = 10, BTN_OPEN = 20, BTN_STOP, BTN_CLOSE_C,
    BTN_VOL_DOWN = 40, BTN_VOL_UP,   /* 底栏音量 -/+ */
    BTN_FN_BACK = 50,         /* 飞牛详情页：返回总览 */
    BTN_FN_CARD = 60,         /* 60~63：飞牛总览页 4 张大卡（CPU/内存/存储/网络） */
    BTN_FN_TAB = 70,          /* 70~73：飞牛详情页左侧的 4 个标签（处理器/内存/存储/网络） */
    BTN_SCR_BASE = 200,       /* 200~203：设置页的息屏时间（常亮、30 秒、1 分钟、5 分钟） */
    BTN_BRI_BASE = 204,       /* 204~207：设置页的屏幕亮度（最亮、亮、标准、较暗） */
    BTN_SCR_OFF_NOW = 210,    /* 设置页：立即息屏 */
    BTN_LOUD = 223, BTN_LED,             /* 设置页：大音量模式、呼吸灯的开关 */
    BTN_ABOUT = 225, BTN_STOCK_UI, BTN_WF_OPEN,   /* 设置页：关于本机；临时恢复原厂界面；Wi-Fi 一行 */
    BTN_CONFIRM_NO = 228, BTN_CONFIRM_YES,   /* 确认框：取消、确定 */
    BTN_SHEET_BACK = 300,      /* Wi-Fi 列表、关于本机：返回 */
    BTN_WF_REFRESH = 301,      /* Wi-Fi 列表：重新扫描 */
    BTN_WF_ROW = 310,          /* 310~325：Wi-Fi 列表里的网络（WF_MAX 个） */
    BTN_WF_FORGET = 330,       /* 330~345：Wi-Fi 列表里的"忘记" */
    BTN_KB_CANCEL = 350,       /* 密码键盘：取消、显示或隐藏密码 */
    BTN_KB_SHOW, BTN_KB_BASE = 400,       /* 400~439：密码键盘的 40 个键 */
    BTN_REL_BASE = 100        /* 100 起：控制面板里设备附属的开关/按钮 */
};

static lv_obj_t *btn_new(lv_obj_t *parent, int x, int y, int w, int h, const char *txt, int font, int id)
{
    lv_obj_t *b = lv_btn_create(parent);
    lv_obj_remove_style_all(b);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_size(b, w, h);
    lv_obj_set_style_radius(b, 10, 0);
    lv_obj_set_style_bg_color(b, C(C_BTN), 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(b, C(C_BTN_PR), LV_STATE_PRESSED);
    lv_obj_add_event_cb(b, panel_btn_cb, LV_EVENT_CLICKED, (void *)(intptr_t)id);
    lv_obj_t *l = label_new(b, 4, 0, w - 8, font, C_TEXT, LV_TEXT_ALIGN_CENTER, txt);
    lv_label_set_long_mode(l, LV_LABEL_LONG_CLIP);   /* 文字太长就裁掉，不换行 */
    lv_obj_center(l);
    return b;
}

static void btn_set_active(lv_obj_t *b, int active)
{
    lv_obj_set_style_bg_color(b, C(active ? C_ON_BD : C_BTN), 0);
}

/* ================= 音量 =================
 * 调的是原厂的"系统音量"（0 到 40），小智的声音和原厂的声音都按它的大小输出。
 * 原厂桌面处理音量键时，调用原厂接口 sound_set_sys_volume，每按一次把音量加减 4。
 * 这个接口没有直接操作硬件，它给原厂的消息服务 msg_server 发一条消息。xzui 加载不了原厂的接口库，
 * 所以这里按照同样的格式自己发送：通过本地套接字连接 /tmp/service/msg_server，
 * 发送 16 字节的命令头 [命令码, 是否需要回复, 0, 内容长度]，后面跟着内容。
 *   设置音量：命令码 0x456，内容是 4 字节的音量值，不需要回复
 *   读取音量：命令码 0x457，需要回复。回复的头是 [结果（1 表示成功）, 0, 0, 内容长度]，后面是 4 字节的音量值
 * 原厂接口在发送之前，会按下面第一张表把音量换成一个较小的值，读回来的时候再按第二张表换算回去。
 * 这里沿用同样的换算，所以这里的音量和原厂音量条上的一致。
 * （两张表取自原厂接口库 libmsg_server_api.so。原厂的 louder_volume_mode 设置打开时，原厂接口不做换算；
 * 这里没有读取这个设置，仍然按换算处理。）
 * 按下音量键时弹出音量条，3 秒之后自动消失。 */
static lv_obj_t *g_vol_lbl, *g_vol_btn_dn, *g_vol_btn_up;
static lv_obj_t *g_volpop = NULL;      /* 浮动音量条 */
static lv_obj_t *g_volpop_bar = NULL;  /* 音量条填充 */
static lv_obj_t *g_volpop_lbl = NULL;
#define VOL_MIN 0
#define VOL_MAX 40
#define VOL_STEP 4                      /* 每按一次音量键变化的量，和原厂相同 */
#define VOL_SRV_PATH "/tmp/service/msg_server"
#define VOLPOP_TRACK_W 368    /* 音量条槽内宽（填充最大到这么宽） */
/* 发送时的换算：音量在 [最小值, 最大值] 之间时，换成第三列的值 */
static const int VOL_MAP[11][3] = {
    { 0, 0, 0 },    { 1, 4, 14 },   { 5, 8, 18 },   { 9, 12, 20 },  { 13, 16, 22 },
    { 17, 20, 24 }, { 21, 24, 26 }, { 25, 28, 28 }, { 29, 32, 29 }, { 33, 36, 30 },
    { 37, 40, 32 },
};
/* 读取时的换算：msg_server 返回的值在 [最小值, 最大值] 之间时，换回第三列的音量 */
static const int VOL_REF[11][3] = {
    { 0, 0, 0 },    { 1, 14, 4 },   { 15, 18, 8 },  { 19, 20, 12 }, { 21, 22, 16 },
    { 23, 24, 20 }, { 25, 26, 24 }, { 27, 28, 28 }, { 29, 29, 32 }, { 30, 30, 36 },
    { 31, 40, 40 },
};

static void vol_label_update(void)
{
    char s[16];
    if (g_vol_lbl) {
        snprintf(s, sizeof(s), "音量 %d%%", (g_vol * 100 + VOL_MAX / 2) / VOL_MAX);
        label_set(g_vol_lbl, s);
    }
    if (g_volpop_lbl) {
        snprintf(s, sizeof(s), "音量 %d%%", (g_vol * 100 + VOL_MAX / 2) / VOL_MAX);
        label_set(g_volpop_lbl, s);
    }
    if (g_volpop_bar) {
        int w = (int)(VOLPOP_TRACK_W * (g_vol - VOL_MIN) / (VOL_MAX - VOL_MIN));  /* 满值=槽宽 */
        if (w < 4) w = 4;
        lv_obj_set_width(g_volpop_bar, w);
    }
}

static void volpop_hide_cb(lv_timer_t *t)
{
    LV_UNUSED(t);
    if (g_volpop) lv_obj_add_flag(g_volpop, LV_OBJ_FLAG_HIDDEN);
}

static lv_timer_t *g_volpop_timer = NULL;

/* 弹出/刷新音量条，并重置 3 秒隐藏计时 */
static void volpop_show(void)
{
    if (!g_volpop) return;
    lv_obj_clear_flag(g_volpop, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(g_volpop);
    vol_label_update();
    if (g_volpop_timer) {
        lv_timer_reset(g_volpop_timer);
        lv_timer_resume(g_volpop_timer);
    } else {
        g_volpop_timer = lv_timer_create(volpop_hide_cb, 3000, NULL);
    }
}

/* 从套接字读取 n 个字节。每次等待最多 1 秒，msg_server 没有回复时返回 -1 */
static int vol_rd(int fd, void *buf, int n)
{
    unsigned char *p = buf;
    while (n > 0) {
        fd_set rs;
        struct timeval tv;
        FD_ZERO(&rs);
        FD_SET(fd, &rs);
        tv.tv_sec = 1;
        tv.tv_usec = 0;
        int r = select(fd + 1, &rs, NULL, NULL, &tv);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) return -1;
        r = recv(fd, p, n, 0);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) return -1;
        p += r;
        n -= r;
    }
    return 0;
}

/* 把 n 个字节全部写进套接字，失败返回 -1 */
static int vol_wr(int fd, const void *buf, int n)
{
    const unsigned char *p = buf;
    while (n > 0) {
        int r = send(fd, p, n, 0);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        p += r;
        n -= r;
    }
    return 0;
}

/* 连接 msg_server，返回套接字，失败返回 -1。本端的地址和原厂的做法相同，后面带上自己的进程号 */
static int vol_connect(void)
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un a;
    memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX;
    snprintf(a.sun_path, sizeof(a.sun_path), "%s_%d", VOL_SRV_PATH, (int)getpid());
    unlink(a.sun_path);
    if (bind(fd, (struct sockaddr *)&a, (socklen_t)(strlen(a.sun_path) + 2)) != 0) {
        close(fd);
        return -1;
    }
    memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX;
    strcpy(a.sun_path, VOL_SRV_PATH);
    if (connect(fd, (struct sockaddr *)&a, (socklen_t)(strlen(a.sun_path) + 2)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* 读取当前的系统音量（0 到 40），失败返回 -1。大音量模式打开时原厂接口不做换算，这里也一样 */
static int vol_get(void)
{
    int fd = vol_connect();
    if (fd < 0) return -1;
    uint32_t req[4] = { 0x457, 1, 0, 0 };
    uint32_t rep[8];
    int v = -1;
    if (vol_wr(fd, req, sizeof(req)) == 0 && vol_rd(fd, rep, 16) == 0 && rep[0] == 1 && rep[3] == 4 &&
        vol_rd(fd, rep + 4, 4) == 0) {
        v = (int)(int32_t)rep[4];
        if (!g_loud)
            for (int i = 0; i < 11; i++)
                if (v >= VOL_REF[i][0] && v <= VOL_REF[i][1]) { v = VOL_REF[i][2]; break; }
    }
    close(fd);
    return v;
}

/* 把系统音量 v（0 到 40）发给 msg_server，成功返回 0 */
static int vol_send(int v)
{
    if (!g_loud)
        for (int i = 0; i < 11; i++)
            if (v >= VOL_MAP[i][0] && v <= VOL_MAP[i][1]) { v = VOL_MAP[i][2]; break; }
    int fd = vol_connect();
    if (fd < 0) return -1;
    uint32_t req[5] = { 0x456, 0, 0, 4, (uint32_t)v };
    int rc = vol_wr(fd, req, sizeof(req));
    close(fd);
    return rc;
}

/* 按键提示音：已取消（原厂 tinyplay 会继承 grab 的 event2 fd 导致触摸失效，自编译又太麻烦）。
   音量只靠弹出的音量条做视觉反馈。 */
static void vol_beep(void)
{
}

/* 设置系统音量（0 到 40）。发送成功才更新音量条 */
static void vol_set(int v)
{
    if (v < VOL_MIN) v = VOL_MIN;
    if (v > VOL_MAX) v = VOL_MAX;
    if (vol_send(v) != 0) printf("volume: set %d failed errno=%d\n", v, errno);
    else g_vol = v;
    vol_label_update();
}

/* 音量 +/-：先读取当前的系统音量，再加减一档（原厂桌面处理音量键也是这样做的） */
static void vol_step(int delta)
{
    int cur = vol_get();
    if (cur >= 0) g_vol = cur;
    vol_set(g_vol + delta * VOL_STEP);
    vol_beep();
    volpop_show();
}

/* ================= 界面对象 ================= */
static lv_obj_t *g_scr, *g_tv;
static lv_obj_t *g_title, *g_sub, *g_clock, *g_dotbox;
static lv_obj_t *g_wifi[4], *g_batt_fill, *g_batt_out, *g_batt_lbl, *g_chg;
static int g_ha_state = -1;            /* Home Assistant 的连接状态：0 连不上，1 在线，2 没有配置。-1 表示还不知道 */

typedef struct {
    lv_obj_t *card, *lname, *lst, *linfo;
    int dev;
    char name[64], st[96], info[64];
    int on, valid;
} cardui_t;
static cardui_t g_cards[HA_PAGE_MAX * HA_PER_PAGE];
static int g_card_n;

static ha_tab_t g_tab;
static int g_n, g_page = 0;          /* 当前在第几页（从 0 开始） */
/* 页面的种类和顺序。智能家居总在第一页，设置总在最后一页；飞牛信息、电脑信息只在配置了地址时才出现
   （见 xz_conf_load）。g_pk[i] 是第 i 页的种类，g_npages 是页面总数 */
enum { PK_HA, PK_FN, PK_PC, PK_DLG, PK_SET, PK_N };
static int g_pk[PK_N] = { PK_HA, PK_FN, PK_PC, PK_SET };
static int g_npages = PK_N;
static int page_kind(void)
{
    return (g_page >= 0 && g_page < g_npages) ? g_pk[g_page] : PK_HA;
}
static int page_of(int kind)
{
    for (int i = 0; i < g_npages; i++) if (g_pk[i] == kind) return i;
    return -1;
}
static const char *page_title(int kind)
{
    static const char *const T[PK_N] = { "智能家居", "飞牛信息", "电脑信息", "对话", "设置" };
    return T[kind];
}

/* 智能家居聚合滚动容器 */
static lv_obj_t *g_ha_cont;

/* 电脑信息板块。数据来自运行配置 pc_host 指定的接口（见 xz_pc_call）的两个查询：
   第一个给出处理器、内存、磁盘、网卡、显卡、电池和进程数，
   第二个给出按处理器占用排序的进程。接口返回的单位是 MiB、KiBps 和摄氏度，
   温度没有测到时是 null。 */
typedef struct {
    char name[36];
    float cpu;             /* 处理器占用 % */
    float mem_mb;          /* 内存 MiB */
} pc_proc_t;

typedef struct {
    int online;
    char cpu_name[56];
    int cores, lps;                        /* 核数、逻辑处理器数 */
    float cpu_pct, cpu_ghz, cpu_w, cpu_temp;       /* 温度小于 0 表示没有测到 */
    float mem_pct, mem_used_gb, mem_total_gb, mem_cache_gb;
    int has_gpu;
    float gpu_pct, gpu_used_gb, gpu_total_gb, gpu_temp, gpu_w;
    int has_disk;
    char disk_vol[40];
    float disk_size_gb, disk_act_pct, disk_rd_kib, disk_wr_kib, disk_temp;
    int has_net;
    char net_name[24];
    float net_link_mbps, net_rx_kib, net_tx_kib;
    int has_bat, bat_plug;
    float bat_pct;
    float up_hours;                        /* 开机以来的小时数 */
    int nproc;                             /* 进程数 */
    int ntop;
    pc_proc_t top[5];
} pc_info_t;
static pc_info_t g_pc;
static pthread_mutex_t g_pc_mu = PTHREAD_MUTEX_INITIALIZER;
static lv_obj_t *g_pc_state, *g_pc_name, *g_pc_up, *g_pc_bat;
static lv_obj_t *g_pc_disk_title;
static lv_obj_t *g_pc_cpu_arc, *g_pc_mem_arc, *g_pc_gpu_arc, *g_pc_disk_arc;
static lv_obj_t *g_pc_cpu_pct, *g_pc_mem_pct, *g_pc_gpu_pct, *g_pc_disk_pct;
static lv_obj_t *g_pc_cpu_l1, *g_pc_cpu_l2, *g_pc_mem_l1, *g_pc_mem_l2;
static lv_obj_t *g_pc_gpu_l1, *g_pc_gpu_l2, *g_pc_disk_l1, *g_pc_disk_l2;
static lv_obj_t *g_pc_net_l1, *g_pc_net_l2, *g_pc_pcount;
static lv_obj_t *g_pc_pname[5], *g_pc_pcpu[5], *g_pc_pmem[5];
static void pc_update(void);

/* 飞牛信息 */
typedef struct {
    int online;
    char host[24];
    char up[40];        /* 运行时长 */
    char cpu[16], cpu_temp[12], mem_used[16], mem_total[16], mem_pct[16];
    char net_rx[20], net_tx[20];
    int ndisk;
    struct { char mount[12], total[16], used[16], pct[12], temp[16]; } disks[4];
    /* 下面这些给资源监控风格的详情页用（fnos-mon.py 2026-12-19 补充的字段），都是数字的字符串形式 */
    char cores[128];                                    /* 各核心占用 %，逗号分隔，例如 "3.9,5.7,0.0,2.0" */
    char load1[12], load5[12], load15[12];              /* 1 / 5 / 15 分钟平均负载 */
    char mem_avail[16], mem_cached[16];                 /* 可用内存、缓存和缓冲（GB） */
    char swap_used[16], swap_total[16];                 /* 交换分区（GB） */
    char rx_total[16], tx_total[16];                    /* 开机以来累计接收、发送（GB） */
    char disk_rd[16], disk_wr[16];                      /* 磁盘读取、写入速度（KB/s） */
} fn_info_t;
static fn_info_t g_fn;
static pthread_mutex_t g_fn_mu = PTHREAD_MUTEX_INITIALIZER;
static lv_obj_t *g_fn_up, *g_fn_cpu_pct, *g_fn_cpu_temp, *g_fn_mem_pct, *g_fn_mem_used;
static lv_obj_t *g_fn_rx, *g_fn_tx, *g_fn_disk_list, *g_fn_disk2;
static lv_obj_t *g_fn_cpu_arc, *g_fn_mem_arc, *g_fn_disk_arc;
static lv_obj_t *g_fn_disk_pct, *g_fn_ov;
static int g_fn_view, g_fn_dt_kind;     /* 0=总览 1=详情；详情页当前标签 0~3 */
static void fn_update(void);
static void fn_view_show(int v);

/* 控制面板 */
static lv_obj_t *g_mask, *g_panel, *g_p_state, *g_p_temp, *g_p_power, *g_p_mode[5];
static lv_obj_t *g_p_body;       /* 控制面板里的按钮区（内容多时可以上下滑动） */
static int g_panel_dev = -1;
static void panel_close(void);

static const char *const C_MODES[] = { "cool", "heat", "dry", "fan_only", "auto" };
static const char *const C_MODES_CN[] = { "制冷", "制热", "除湿", "送风", "自动" };

/* 小智日志跟踪（判断对话何时开始、何时结束） */
static long g_log_off;
static char g_clock_txt[16];

/* ---------- 日志：跟踪小智是不是在对话，据此让屏 / 接管 ---------- */

/* active：1=小智进入对话（连接中/聆听/说话），0=回到空闲 */
static void on_state(int active)
{
    if (active == g_sess_active) return;
    g_sess_active = active;
    if (g_stub) { dlg_session(active); return; }   /* 替身模式：对话界面由 xzui 自己绘制，不让屏 */
    if (active) {                           /* 原厂 launcher 已经在画它的对话界面，马上停笔 */
        g_self_wake = 0;                    /* 对话真的开始了，按正常的时机等待 */
        yield_begin(0);
        mod_anim();                         /* 占位模块运行时 launcher 自己启动不了对话动画，由这里请求 */
    } else g_quiet_ms = now_ms();           /* 对话结束：开始等原厂动画停稳 */
}

static void log_line(char *ln)
{
    /* 替身模式：对话状态读的是小智的状态文件（见 poll_state），日志里只取"我说的话" */
    if (g_stub) { dlg_log_line(ln); return; }
    if (!strstr(ln, "[STATE]")) return;
    /* 小智的状态行：Connecting / Listening / Speaking 算在对话，Idle 算空闲 */
    if (strstr(ln, "Idle")) on_state(0);
    else if (strstr(ln, "Connecting") || strstr(ln, "Listening") || strstr(ln, "Speaking")) on_state(1);
}

static void poll_log(void)
{
    FILE *lf = fopen(LOG_PATH, "rb");
    if (!lf) return;
    fseek(lf, 0, SEEK_END);
    long end = ftell(lf);
    if (end < g_log_off) g_log_off = 0;        /* 日志被清空/轮转，从头读 */
    if (end > g_log_off) {
        fseek(lf, g_log_off, SEEK_SET);
        static char buf[64 * 1024 + 1];
        size_t want = sizeof(buf) - 1;
        if ((size_t)(end - g_log_off) < want) want = (size_t)(end - g_log_off);
        size_t got = fread(buf, 1, want, lf);
        buf[got] = 0;
        for (size_t i = 0; i < got; i++) if (buf[i] == '\0') buf[i] = '\n';   /* 日志里偶尔混进空字节，当成换行处理 */
        /* 只处理完整的行；最后一行还没写完的留到下次 */
        char *last_nl = NULL;
        for (size_t i = got; i > 0; i--)
            if (buf[i - 1] == '\n') { last_nl = buf + i - 1; break; }
        if (last_nl) {
            g_log_off += (long)(last_nl - buf) + 1;
            *last_nl = 0;
            char *p = buf;
            while (p && p < last_nl) {
                char *e = strchr(p, '\n');
                if (e) *e = 0;
                log_line(p);
                p = e ? e + 1 : NULL;
            }
        }
    }
    fclose(lf);
}

/* 替身模式：读小智的状态文件（每次状态变化时小智都会重写它）。
   这个函数调用得很频繁，这里限制每 100 毫秒读一次 */
static void poll_state(void)
{
    static uint32_t last;
    static char last_state[24];
    uint32_t now = now_ms();
    if (!g_stub || now - last < 100) return;
    last = now;
    char buf[128];
    int fd = open("/tmp/sair_state.json", O_RDONLY);
    if (fd < 0) return;
    int n = (int)read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return;
    buf[n] = '\0';
    static const char key[] = "\"state\":\"";
    const char *s = strstr(buf, key);
    if (!s) return;
    s += sizeof(key) - 1;
    char st[24];
    int i = 0;
    while (s[i] && s[i] != '"' && i < (int)sizeof(st) - 1) { st[i] = s[i]; i++; }
    st[i] = '\0';
    if (!i || strcmp(st, last_state) == 0) return;
    snprintf(last_state, sizeof(last_state), "%s", st);
    dlg_set_state(st);
    /* Connecting / Listening / Speaking 算在对话中，其余状态（Idle、Starting、Activating、Cleaning）算空闲 */
    int active = !strcmp(st, "Connecting") || !strcmp(st, "Listening") || !strcmp(st, "Speaking");
    on_state(active);
}

/* ---------- 顶栏 / 底栏 ---------- */
static void header_update(void)
{
    char t[48];
    snprintf(t, sizeof(t), "%s", page_title(page_kind()));
    lv_obj_set_style_text_color(g_title, C(C_TEXT), 0);
    /* 没有底栏了，Home Assistant 的连接状态接在标题后面显示 */
    if (page_kind() == PK_HA) {
        if (!xz_conf(XC_HA_HOST)[0]) {
            snprintf(t, sizeof(t), "%s  未配置", page_title(PK_HA));
            lv_obj_set_style_text_color(g_title, C(C_DIM), 0);
        } else if (!ha_online()) {
            snprintf(t, sizeof(t), "%s  连不上", page_title(PK_HA));
            lv_obj_set_style_text_color(g_title, C(C_WARN), 0);
        }
    }
    label_set(g_title, t);
    lv_obj_add_flag(g_sub, LV_OBJ_FLAG_HIDDEN);
    /* 页码圆点：每个页面一个 */
    lv_obj_clean(g_dotbox);
    for (int i = 0; i < g_npages; i++)
        box_new(g_dotbox, i * 20, 0, 8, 8, i == g_page ? C_ACCENT : C_BORDER, LV_RADIUS_CIRCLE);
}

/* 顶部的独立对话键（按键码 167，从触摸屏接口 event2 上报）：空闲时按下唤醒小智。
 * 触摸屏被 xzui 独占，原厂系统收不到这个键，所以由 xzui 来做原厂桌面会做的事：
 * 直接请求运行原厂的对话界面（wiki SAY_HI）。它出场后自己会唤醒小智，这也是原厂按键唤醒的做法
 * （2026-12-19 设备 .60 实测：请求发出后约 0.1 秒开始播放动画，随后小智被唤醒）。
 * 小智一被唤醒就会用原厂对话界面，所以这里立刻让屏；之后的过程和被语音唤醒一样（见 on_state）。
 * 没启用占位模块时，改为写命令文件唤醒（小智要 1 秒多后才看到，慢一些）。 */
static void handle_wake_key(void)
{
    if (g_stub) {                           /* 替身模式：没有原厂对话界面。空闲时直接让小智开始对话，并先切到对话页；
                                               对话中再按一次 = 结束对话 */
        if (g_sess_active) {
            xz_local_post("/api/assistant/abort");
            printf("[KEY] WAKE -> end dialog\n");
        } else {
            dlg_wait_start();
            wake_by_cmd_file();
        }
        return;
    }
    g_self_wake = 1;
    yield_begin(200);
    if (g_mod_on && xz_mq_send("manager", 0x20, XZMOD_ANIM) == 0) return;
    printf("dialog animation request failed errno=%d, falling back to command file\n", errno);
    wake_by_cmd_file();
}

/* 主页键：回到第一屏（智能家居）的最上面。
 * 收起打开的控制面板或详情页，切到第一屏，并把设备列表滚回顶部。
 * 对话中按下 = 结束对话并回到 xzui（在 handle_key 里处理）。 */
static void handle_home_key(void)
{
    sheet_close();          /* 二级界面、密码键盘、确认框都盖在页面上面，先关掉 */
    panel_close();
    fn_view_show(0);
    if (g_tv) lv_obj_set_tile_id(g_tv, 0, 0, LV_ANIM_OFF);
    if (g_ha_cont) lv_obj_scroll_to_y(g_ha_cont, 0, LV_ANIM_OFF);
}

/* 返回键：返回上一级，不改变当前在哪一屏。
 * 智能家居页打开了设备控制面板 → 关掉面板；飞牛信息页进了详情 → 回到总览。
 * 没有可以退出的二级界面时不做任何事。对话中按下 = 退出对话回到 xzui（在 handle_key 里处理）。 */
static void handle_back_key(void)
{
    if (g_cfm) { cfm_close(); return; }  /* 确认框在最上面 */
    if (g_kb) { kb_close(); return; }    /* 密码键盘盖在 Wi-Fi 列表上面 */
    if (g_sheet) { sheet_close(); return; }
    if (g_panel_dev >= 0) { panel_close(); return; }     /* 控制面板盖在任何一屏上面，先关它 */
    if (g_fn_view) fn_view_show(0);
}

/* 调试：环境变量 XZ_KEY=<按键码>。启动 3 秒后模拟按下一次这个键，并打印处理前后的界面状态。
 * 设备上没有办法往触摸屏接口注入按键，实体按键也没法代按，所以用这个开关验证按键处理逻辑
 * （配合 XZ_PANEL=n 打开设备控制面板、XZ_PAGE=1 和 XZ_FND=n 打开飞牛详情页）。 */
static void dbg_key_timer(lv_timer_t *t)
{
    lv_timer_del(t);
    printf("[XZ_KEY] before: yield=%d panel=%d fn_detail=%d page=%d\n", g_yield, g_panel_dev, g_fn_view, g_page);
    if (atoi(getenv("XZ_KEY")) == -1) {      /* XZ_KEY=-1：把设备控制面板的内容往下滚 150 像素，验证它确实能滚动 */
        if (g_p_body) lv_obj_scroll_to_y(g_p_body, 150, LV_ANIM_OFF);
        printf("[XZ_KEY] panel scrolled to %d\n", g_p_body ? (int)lv_obj_get_scroll_y(g_p_body) : -1);
    } else {
        handle_key(atoi(getenv("XZ_KEY")), 1);
    }
    printf("[XZ_KEY] after:  yield=%d panel=%d fn_detail=%d page=%d\n", g_yield, g_panel_dev, g_fn_view, g_page);
}

static void on_tile_changed(lv_event_t *e)
{
    LV_UNUSED(e);
    /* 这个版本没有 lv_obj_get_tile_id：用当前活动分页的横坐标算出是第几页 */
    lv_obj_t *act = lv_tileview_get_tile_act(g_tv);
    g_page = act ? (int)(lv_obj_get_x(act) / SCR_W) : 0;
    header_update();
    panel_close();      /* 切页时收起控制面板 */
    if (page_kind() != PK_FN) fn_view_show(0);   /* 离开飞牛页回到总览 */
}

static void sysinfo_update(void)
{
    read_sysinfo();
    int lvl = !g_wifi_ok ? 0 : (g_wifi_q >= 70 ? 4 : g_wifi_q >= 45 ? 3 : g_wifi_q >= 25 ? 2 : 1);
    for (int i = 0; i < 4; i++)
        lv_obj_set_style_bg_color(g_wifi[i], C(i < lvl ? (lvl <= 1 ? C_WARN : C_TEXT) : C_BORDER), 0);
    int pct = g_batt < 0 ? 0 : (g_batt > 100 ? 100 : g_batt);
    lv_obj_set_width(g_batt_fill, pct > 0 ? 1 + (pct * 26) / 100 : 0);
    uint32_t col = g_batt_chg ? C_ON_BD : (pct <= 15 ? C_WARN : C_TEXT);
    lv_obj_set_style_bg_color(g_batt_fill, C(col), 0);
    lv_obj_set_style_border_color(g_batt_out, C(col), 0);
    if (g_batt_chg) lv_obj_clear_flag(g_chg, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(g_chg, LV_OBJ_FLAG_HIDDEN);
    if (g_batt >= 0) {
        char s[16];
        snprintf(s, sizeof(s), "%d%%", g_batt);
        label_set(g_batt_lbl, s);
    } else {
        label_set(g_batt_lbl, "--");
    }
}

static void timer_sysinfo(lv_timer_t *t)
{
    LV_UNUSED(t);
    sysinfo_update();
    /* Home Assistant 的连接状态显示在顶栏标题后面，状态变了才更新一次 */
    int st = !xz_conf(XC_HA_HOST)[0] ? 2 : (ha_online() ? 1 : 0);
    if (st != g_ha_state) {
        g_ha_state = st;
        header_update();
    }
}

/* ================= 覆盖原厂桌面 =================
 * 原厂桌面的星空是 2 帧/秒的动画：launcher 每 500ms 把桌面重新画进后台缓冲、再翻页
 * （2026-12-19 设备 .60 实测：pan 每 500ms 在 0 和 800 之间翻转一次）。
 * 翻页后的那一瞬间屏幕上是原厂桌面，要等 xzui 下一次重画才被盖回去。以前只靠主循环每 50ms 一次的
 * 整屏重绘，原厂桌面每次会露出最长 50ms——没在对话时屏幕也会一闪一闪。
 * 所以另起一个线程盯着翻页位置：一变就立刻把整幅画面从快照（g_snapT）按行拷进新的显示缓冲
 * （帧缓存写入本身很快，fbbench 实测整屏 8 字节一次写约 1ms）。
 * launcher 翻页很准时（间隔约 500ms，抖动几毫秒），cover_thread 平时每 1ms 看一眼就够；
 * 快到下一次翻页的时间点时改成空转紧盯着，翻页后立刻就能补帧。
 * 绝不写 FBIOPUT——写会和 launcher 打架（闪烁/黑屏/看门狗重启，2026-12-03 实测）。 */
static uint32_t g_fast_blits;        /* 翻页后快速补帧的次数（XZ_PERF 时打印） */

static void *cover_thread(void *arg)
{
    (void)arg;
    struct fb_var_screeninfo v;
    unsigned last = 0xFFFFFFFF;
    uint32_t t_flip = 0, interval = 0;     /* 上次翻页的时刻、最近一次翻页间隔 */
    for (;;) {
        uint32_t now = now_ms();
        int flipped = (g_fb_fd >= 0 && ioctl(g_fb_fd, FBIOGET_VSCREENINFO, &v) == 0 && v.yoffset != last);
        if (flipped) {
            uint32_t gap = now - t_flip;
            t_flip = now;
            last = v.yoffset;
            g_fb_yoff = (int)v.yoffset;
            g_fb_base = (size_t)v.yoffset * (size_t)g_fb_line;    /* 先切到新的显示缓冲，下面才是往它里面补帧 */
            interval = (gap >= 200 && gap <= 1500) ? gap : 0;     /* 只对稳定的慢速翻页做时间预测 */
            if (!g_yield) {                     /* 让屏期间不补帧，但翻页位置照常跟踪 */
                lv_area_t a = { 0, 0, SCR_W - 1, SCR_H - 1 };
                snap_show(g_fb + g_fb_base, g_fb_line, &a);
                g_fast_blits++;
            }
        } else {
            uint32_t since = now - t_flip;
            if (!interval || since < interval - 15 || since > interval + 60) usleep(1000);
            /* 快到下一次翻页的时间点（前后几十毫秒）：空转盯着 */
        }
    }
    return NULL;
}

/* 每 50ms 检查一次：跟着 launcher 的翻页位置走；每 10 次（500ms）才整屏重绘一遍兜底。
 * 现在盖原厂桌面主要靠 cover_thread 翻页后补帧，画面没变时不必每 50ms 重画整屏
 * （整屏重画一次要转着更新快照再拷回屏幕，约 10ms）。 */
static void timer_cover(lv_timer_t *t)
{
    static int tick, mod_tick;
    LV_UNUSED(t);
    tv_loop_check();
    if (g_stub) return;   /* 替身模式下没有原厂桌面的画面需要覆盖：不跟踪翻页，也不必每半秒整屏重画一遍
                             （画面有变化时界面库自己会重画），空闲时能省下不少处理器时间 */
    if (g_yield) { yield_poll(); return; }   /* 让屏期间不画，只判断什么时候可以接管 */
    if (++mod_tick >= 40) { mod_tick = 0; mod_ensure(); }   /* 每 2 秒确认一次占位模块还在运行（比如原厂动画播完之后） */
    struct fb_var_screeninfo v;
    if (g_fb_fd >= 0 && ioctl(g_fb_fd, FBIOGET_VSCREENINFO, &v) == 0 && (int)v.yoffset != g_fb_yoff) {
        g_fb_yoff = (int)v.yoffset;          /* 补帧线程要是被耽搁了，这里兜底跟上翻页位置 */
        g_fb_base = (size_t)v.yoffset * (size_t)g_fb_line;
    }
    if (++tick >= 10) { tick = 0; lv_obj_invalidate(lv_scr_act()); }
}

static void timer_clock(lv_timer_t *t)
{
    LV_UNUSED(t);
    char s[16];
    time_t now = time(NULL);
    /* 设备时钟存的已是北京时间，所以用 gmtime()，不能用 localtime()（会被时区再加 8 小时） */
    struct tm *tm = gmtime(&now);
    snprintf(s, sizeof(s), "%02d:%02d", tm->tm_hour, tm->tm_min);
    if (strcmp(s, g_clock_txt) != 0) {
        snprintf(g_clock_txt, sizeof(g_clock_txt), "%s", s);
        label_set(g_clock, s);
    }
}

/* ---------- 控制面板 ---------- */
/* 面板里的附属按钮（同设备的其他开关、按钮）最多放这些个。
   记实体 id 而不是下标：设备表每次轮询都会重建，下标可能变，实体 id 不会。 */
#define PANEL_REL_MAX 15
typedef struct { char eid[64]; lv_obj_t *btn, *lbl; } prel_t;
static prel_t g_p_rel[PANEL_REL_MAX];
static int g_p_rel_n;
static lv_obj_t *g_p_info;

static const ha_rel_t *rel_find(const char *eid)
{
    for (int i = 0; i < g_tab.nrel; i++)
        if (!strcmp(g_tab.rel[i].eid, eid)) return &g_tab.rel[i];
    return NULL;
}

static void panel_refresh(void)
{
    if (g_panel_dev < 0 || !g_panel || g_panel_dev >= g_n) return;
    ha_dev_t *d = &g_tab.d[g_panel_dev];
    char s[400], st[96];
    dev_panel_text(&g_tab, g_panel_dev, st, sizeof(st));
    label_set(g_p_state, st);
    int on = !strcmp(d->state, "on") || !strcmp(d->state, "playing") || !strcmp(d->state, "open");
    if (d->type == DT_CLIMATE) {
        int heat = strcmp(d->state, "off") != 0;
        label_set(lv_obj_get_child(g_p_power, 0), heat ? "关机" : "开机");
        btn_set_active(g_p_power, heat);
        label_set(g_p_temp, d->target[0] ? d->target : "--");
        for (int i = 0; i < 5; i++)
            if (g_p_mode[i]) btn_set_active(g_p_mode[i], heat && !strcmp(d->mode, C_MODES[i]));
    } else if (d->type == DT_TOGGLE && g_p_power) {
        /* 多开关设备：主实体按钮写它自己的名字；单个开关：写"开启/关闭" */
        int multi = d->n_sw > 0 || d->n_btn > 0;
        label_set(lv_obj_get_child(g_p_power, 0), multi ? d->short_name : (on ? "关闭" : "开启"));
        btn_set_active(g_p_power, on);
        lv_obj_set_style_text_color(lv_obj_get_child(g_p_power, 0), C(on ? C_BLACK : C_TEXT), 0);
    }
    for (int i = 0; i < g_p_rel_n; i++) {
        const ha_rel_t *r = rel_find(g_p_rel[i].eid);
        int act = (r && ha_rel_is_on(r));
        btn_set_active(g_p_rel[i].btn, act);
        lv_obj_set_style_text_color(g_p_rel[i].lbl, C(act ? C_BLACK : C_TEXT), 0);
    }
    if (g_p_info) {
        dev_info_line(&g_tab, g_panel_dev, s, sizeof(s));
        label_set(g_p_info, s);
    }
}

static void panel_close(void)
{
    if (g_mask) { lv_obj_del(g_mask); g_mask = NULL; }
    g_panel = NULL;
    g_p_body = NULL;          /* 按钮区随面板一起删除了 */
    g_panel_dev = -1;
}

/* 在面板里摆附属按钮：先开关、后按钮，按顺序填进 rows 行 cols 列的格子，从第 start 格开始放 */
static void panel_add_rel(lv_obj_t *p, int x0, int y0, int rows, int cols, int w, int h, int gap, int start)
{
    int i = start;
    for (int pass = 0; pass < 2; pass++) {
        int kind = pass == 0 ? RK_SW : RK_BTN;
        for (const ha_rel_t *r = ha_rel_next(&g_tab, g_panel_dev, kind, NULL);
             r && g_p_rel_n < PANEL_REL_MAX; r = ha_rel_next(&g_tab, g_panel_dev, kind, r)) {
            if (r->kind == RK_SW && !strncmp(r->eid, "climate.", 8)) continue;   /* 同设备的另一台空调不在这里切 */
            /* 和面板主开关重复的不放：米家会为空调/灯再建一个"空调 开关"、"指示灯 开关"，
               它们和主实体的开关、指示灯是同一个东西 */
            if (r->kind == RK_SW && g_tab.d[g_panel_dev].type == DT_CLIMATE && !strcmp(r->name, "空调 开关")) continue;
            if (r->kind == RK_SW && !strncmp(r->eid, "light.", 6)) continue;       /* 指示灯单独一格，没地方 */
            int row = i / cols;
            if (row >= rows) return;
            lv_obj_t *b = btn_new(p, x0 + (i % cols) * (w + gap), y0 + row * (h + gap), w, h,
                                  r->name, F16, BTN_REL_BASE + g_p_rel_n);
            snprintf(g_p_rel[g_p_rel_n].eid, sizeof(g_p_rel[0].eid), "%s", r->eid);
            g_p_rel[g_p_rel_n].btn = b;
            g_p_rel[g_p_rel_n].lbl = lv_obj_get_child(b, 0);
            g_p_rel_n++;
            i++;
        }
    }
}

static void panel_btn_cb(lv_event_t *e)
{
    int id = (int)(intptr_t)lv_event_get_user_data(e);
    if (getenv("XZ_CLICKDBG")) printf("[CLICK] id=%d\n", id);   /* 调试：环境变量 XZ_CLICKDBG，打印每次点到了什么 */
    if (id == BTN_VOL_DOWN) { vol_set(g_vol - 2); volpop_show(); return; }
    if (id == BTN_VOL_UP)   { vol_set(g_vol + 2); volpop_show(); return; }
    if (id >= BTN_FN_CARD && id < BTN_FN_CARD + 4) { fn_detail_show(id - BTN_FN_CARD); return; }
    if (id >= BTN_FN_TAB && id < BTN_FN_TAB + 4) { fn_detail_show(id - BTN_FN_TAB); return; }
    if (id == BTN_FN_BACK) { fn_view_show(0); return; }
    /* ---- 设置页 ---- */
    if (id >= BTN_SCR_BASE && id < BTN_SCR_BASE + 4) { scr_sec_set(id - BTN_SCR_BASE); return; }
    if (id >= BTN_BRI_BASE && id < BTN_BRI_BASE + 4) { bright_set(id - BTN_BRI_BASE); return; }
    if (id == BTN_SCR_OFF_NOW) { screen_backlight(0); return; }
    if (id == BTN_LOUD) { loud_set(!g_loud); return; }
    if (id == BTN_LED) { led_set(!g_led); return; }
    if (id == BTN_ABOUT) { about_sheet_open(); return; }
    if (id == BTN_WF_OPEN) { wf_sheet_open(); return; }
    if (id == BTN_STOCK_UI) { cfm_open(1, -1); return; }
    /* ---- 二级界面：Wi-Fi 列表、关于本机、密码键盘、确认框 ---- */
    if (id == BTN_SHEET_BACK) { sheet_close(); return; }
    if (id == BTN_WF_REFRESH) { wf_scan_start(); return; }
    if (id >= BTN_WF_ROW && id < BTN_WF_ROW + WF_MAX) { wf_row_click(id - BTN_WF_ROW); return; }
    if (id >= BTN_WF_FORGET && id < BTN_WF_FORGET + WF_MAX) { cfm_open(2, id - BTN_WF_FORGET); return; }
    if (id == BTN_KB_CANCEL) { kb_close(); return; }
    if (id == BTN_KB_SHOW) { if (g_kb) { g_kb_show = !g_kb_show; kb_render(); } return; }
    if (id >= BTN_KB_BASE && id < BTN_KB_BASE + 40) { if (g_kb) kb_key(id - BTN_KB_BASE); return; }
    if (id == BTN_CONFIRM_NO) { cfm_close(); return; }
    if (id == BTN_CONFIRM_YES) { cfm_yes(); return; }
    if (g_panel_dev < 0 || g_panel_dev >= g_n) return;
    if (id == BTN_CLOSE) { panel_close(); return; }

    if (id >= BTN_REL_BASE) {           /* 设备附属的开关/按钮 */
        int k = id - BTN_REL_BASE;
        if (k >= 0 && k < PANEL_REL_MAX) {
            const ha_rel_t *r = rel_find(g_p_rel[k].eid);
            if (r) ha_control(r->eid, r->kind == RK_BTN ? "press" : "toggle", NULL);
        }
        return;
    }

    ha_dev_t *d = &g_tab.d[g_panel_dev];
    char j[64];
    if (d->type == DT_CLIMATE) {
        if (id == BTN_POWER) {
            if (!strcmp(d->state, "off")) ha_control(d->eid, "set_hvac_mode", "\"hvac_mode\":\"cool\"");
            else ha_control(d->eid, "turn_off", NULL);
        } else if (id == BTN_TEMP_DOWN || id == BTN_TEMP_UP) {
            double t = d->target[0] ? atof(d->target) : 24.0;
            double lo = d->tmin[0] ? atof(d->tmin) : 16.0;      /* 用这台空调自己的温度范围 */
            double hi = d->tmax[0] ? atof(d->tmax) : 30.0;
            t += (id == BTN_TEMP_UP ? 0.5 : -0.5);
            if (t < lo) t = lo;
            if (t > hi) t = hi;
            snprintf(j, sizeof(j), "\"temperature\":%.1f", t);
            ha_control(d->eid, "set_temperature", j);
            snprintf(d->target, sizeof(d->target), "%.1f", t);
        } else if (id >= BTN_MODE_BASE && id < BTN_MODE_BASE + 5) {
            snprintf(j, sizeof(j), "\"hvac_mode\":\"%s\"", C_MODES[id - BTN_MODE_BASE]);
            ha_control(d->eid, "set_hvac_mode", j);
        }
    } else if (d->type == DT_OPENING) {
        if (id == BTN_OPEN) ha_control(d->eid, "open_cover", NULL);
        else if (id == BTN_STOP) ha_control(d->eid, "stop_cover", NULL);
        else if (id == BTN_CLOSE_C) ha_control(d->eid, "close_cover", NULL);
    } else {
        if (id == BTN_POWER) ha_control(d->eid, "toggle", NULL);
    }
    panel_refresh();
}

static void mask_click_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    panel_close();
}

static void panel_open(int idx)
{
    if (idx < 0 || idx >= g_n) return;
    const ha_dev_t *d = &g_tab.d[idx];
    if (d->type == DT_READONLY || d->stale) return;
    if (!strcmp(d->state, "unavailable") || !strcmp(d->state, "unknown")) return;
    panel_close();
    g_panel_dev = idx;
    g_p_rel_n = 0;
    g_p_power = NULL;
    g_p_info = NULL;
    for (int i = 0; i < 5; i++) g_p_mode[i] = NULL;

    g_mask = box_new(lv_layer_top(), 0, 0, SCR_W, SCR_H, 0, 0);
    lv_obj_set_style_bg_color(g_mask, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(g_mask, LV_OPA_50, 0);
    lv_obj_add_flag(g_mask, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(g_mask, mask_click_cb, LV_EVENT_CLICKED, NULL);

    int pw = 700, ph = 420;
    int body_y = 84, body_h = ph - body_y - 34;      /* 上面 84 是标题和状态，下面 34 是关闭提示，中间是按钮区 */
    lv_obj_t *p = box_new(g_mask, (SCR_W - pw) / 2, (SCR_H - ph) / 2, pw, ph, C_PANEL, 14);
    g_panel = p;
    lv_obj_add_flag(p, LV_OBJ_FLAG_CLICKABLE);       /* 点在面板上（包括标题栏）不算"点面板外"，不会关面板 */
    obj_set_glass(p);
    label_new(p, 24, 14, 0, F26, C_TEXT, LV_TEXT_ALIGN_LEFT, d->name);
    g_p_state = label_new(p, 24, 54, pw - 110, F20, C_ACCENT, LV_TEXT_ALIGN_LEFT, "");
    btn_new(p, pw - 64, 12, 44, 36, "X", F20, BTN_CLOSE);

    /* 按钮区：附属开关多的设备（十几个按钮）一屏放不下，可以上下滑动。
       按住按钮或按住空白处拖动都能滑动；只是点一下按钮时仍然照常触发，不会滑动。 */
    lv_obj_t *body = box_new(p, 0, body_y, pw, body_h, 0, 0);
    lv_obj_add_flag(body, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_scroll_dir(body, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(body, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_set_style_pad_bottom(body, 12, 0);
    g_p_body = body;

    if (d->type == DT_CLIMATE) {
        /* 电源 / 温度 - + / 五个模式，下面是这台空调自己的附属开关（摆风、辅热、ECO…） */
        g_p_power = btn_new(body, 24, 8, 120, 72, "", F22, BTN_POWER);
        btn_new(body, 164, 8, 64, 72, "-", F30, BTN_TEMP_DOWN);
        g_p_temp = label_new(body, 236, 12, 150, F36, C_TEXT, LV_TEXT_ALIGN_CENTER, "");
        label_new(body, 392, 22, 0, F20, C_DIM, LV_TEXT_ALIGN_LEFT, "C");
        btn_new(body, 416, 8, 64, 72, "+", F30, BTN_TEMP_UP);
        for (int i = 0; i < 5; i++)
            g_p_mode[i] = btn_new(body, 24 + i * 130, 92, 122, 50, C_MODES_CN[i], F20, BTN_MODE_BASE + i);
        panel_add_rel(body, 24, 150, 3, 5, 122, 36, 8, 0);      /* 5 列最多 3 排（15 个），和上面模式按钮对齐 */
        g_p_info = label_new(body, 24, 282, pw - 48, F16, C_DIM, LV_TEXT_ALIGN_LEFT, "");
        lv_label_set_long_mode(g_p_info, LV_LABEL_LONG_CLIP);
    } else if (d->type == DT_OPENING) {
        btn_new(body, 24, 36, 200, 96, "打开", F22, BTN_OPEN);
        btn_new(body, 240, 36, 200, 96, "暂停", F22, BTN_STOP);
        btn_new(body, 456, 36, 200, 96, "关闭", F22, BTN_CLOSE_C);
    } else if (d->n_sw > 0 || d->n_btn > 0) {
        /* 多开关设备（比如三键墙开关、破壁机）：3 列格子，第一格是主实体，其余是附属开关和按钮。
           按钮再多也全部列出（最多 16 个，放不下就滑动），说明文字排在最后一排下面。 */
        int bw = (pw - 48 - 2 * 12) / 3, bh = 40, gap = 12;
        g_p_power = btn_new(body, 24, 8, bw, bh, d->short_name, F20, BTN_POWER);
        panel_add_rel(body, 24, 8, PANEL_REL_MAX, 3, bw, bh, gap, 1);
        int rows = (1 + g_p_rel_n + 2) / 3;                    /* 实际用了几排 */
        g_p_info = label_new(body, 24, 8 + rows * (bh + gap) + 4, pw - 48, F16, C_DIM, LV_TEXT_ALIGN_LEFT, "");
        lv_label_set_long_mode(g_p_info, LV_LABEL_LONG_CLIP);
    } else {
        g_p_power = btn_new(body, (pw - 180) / 2, 36, 180, 84, "", F22, BTN_POWER);
    }
    label_new(p, 24, ph - 30, 0, F16, C_DIM, LV_TEXT_ALIGN_LEFT, "点 X 或面板外关闭");
    panel_refresh();
}

/* ---------- 智能家居卡片 ---------- */
static void card_click_cb(lv_event_t *e)
{
    panel_open((int)(intptr_t)lv_event_get_user_data(e));
}

static lv_obj_t *card_new(lv_obj_t *tile, int slot, int dev)
{
    /* 一屏正好显示 4 行：页面高 424，卡片高 94，行间距 10，上下各留 9（4×94 + 3×10 + 9×2 = 424） */
    int col = slot % 2, row = slot / 2;
    int x = 14 + col * (380 + 12), y = 9 + row * (94 + 10);
    cardui_t *c = &g_cards[g_card_n];
    c->card = box_new(tile, x, y, 380, 94, C_PANEL, 10);
    lv_obj_set_style_border_width(c->card, 1, 0);
    lv_obj_set_style_border_color(c->card, C(C_BORDER), 0);
    lv_obj_set_style_border_opa(c->card, LV_OPA_COVER, 0);
    c->lname = label_new(c->card, 16, 11, 348, F22, C_TEXT, LV_TEXT_ALIGN_LEFT, "");
    c->lst = label_new(c->card, 16, 50, 200, F20, C_DIM, LV_TEXT_ALIGN_LEFT, "");
    c->linfo = label_new(c->card, 204, 52, 160, F20, C_ACCENT, LV_TEXT_ALIGN_RIGHT, "");
    c->dev = dev;
    lv_obj_add_flag(c->card, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(c->card, card_click_cb, LV_EVENT_CLICKED, (void *)(intptr_t)dev);
    g_card_n++;
    return c->card;
}

static void cards_update(void)
{
    if (g_ha_empty) {
        if (g_n == 0) {
            if (!xz_conf(XC_HA_HOST)[0]) label_set(g_ha_empty, "还没有配置 Home Assistant\n请在 /var/upgrade/xzui.conf 里填写\nha_host 和 ha_token");
            else label_set(g_ha_empty, ha_online() ? "Home Assistant 里没有可显示的设备"
                                                   : "连接不上 Home Assistant");
            lv_obj_clear_flag(g_ha_empty, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(g_ha_empty, LV_OBJ_FLAG_HIDDEN);
        }
    }
    for (int i = 0; i < g_card_n; i++) {
        cardui_t *c = &g_cards[i];
        if (c->dev >= g_n) {
            lv_obj_add_flag(c->card, LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        lv_obj_clear_flag(c->card, LV_OBJ_FLAG_HIDDEN);
        ha_dev_t *d = &g_tab.d[c->dev];
        int on = 0;
        char st[96], info[64];
        dev_status_text(&g_tab, i, &on, st, sizeof(st), info, sizeof(info));
        label_set(c->lname, d->name);
        label_set(c->lst, st);
        label_set(c->linfo, info);
        /* 高亮：开启绿色，关闭深色；状态为"离线/不可用"时红色 */
        uint32_t bg = (d->type != DT_READONLY && on) ? C_ON_BG : C_PANEL;
        uint32_t bd = (d->type != DT_READONLY && on) ? C_ON_BD : C_BORDER;
        if (!strcmp(st, "离线") || !strcmp(st, "不可用")) bd = C_WARN;
        obj_set_bg(c->card, bg);
        lv_obj_set_style_border_color(c->card, C(bd), 0);
        uint32_t sc = on ? C_TEXT : C_DIM;
        if (!strcmp(st, "离线") || !strcmp(st, "不可用")) sc = C_WARN;
        else if (d->type == DT_READONLY) sc = C_ACCENT;
        lv_obj_set_style_text_color(c->lst, C(sc), 0);
    }
}

/* ---------- 页面搭建 ---------- */
/* 新建一页分页。尺寸和位置必须用像素值显式设置：lv_tileview_add_tile 是按父容器
 * "当时的尺寸"算的，而刚设置的宽高要等布局计算才生效，否则会按默认的 130x130 来算。 */
static lv_obj_t *tile_new(int col, lv_dir_t dir)
{
    lv_obj_t *t = lv_tileview_add_tile(g_tv, (uint8_t)col, 0, dir);
    lv_obj_remove_style_all(t);
    lv_obj_set_size(t, SCR_W, SCR_H - TOP_H - BOT_H);
    lv_obj_set_pos(t, col * SCR_W, 0);
    lv_obj_clear_flag(t, LV_OBJ_FLAG_SCROLLABLE);
    return t;
}

/* ---------- 板块 1：智能家居（可滚动聚合卡片） ---------- */
static void build_ha_tile(lv_obj_t *tile)
{
    /* 纵向滚动容器：所有设备卡片按 2 列网格堆叠，可上下滚动 */
    g_ha_cont = box_new(tile, 0, 0, SCR_W, SCR_H - TOP_H - BOT_H, 0, 0);
    lv_obj_add_flag(g_ha_cont, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(g_ha_cont, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_set_scroll_dir(g_ha_cont, LV_DIR_VER);
    /* 卡片放进滚动容器；card_new 里用 slot 算行列坐标 */
    for (int s = 0; s < DEV_MAX; s++)
        card_new(g_ha_cont, s, s);
    g_ha_empty = label_new(g_ha_cont, 40, 180, 720, F22, C_DIM, LV_TEXT_ALIGN_CENTER, "");
    lv_obj_add_flag(g_ha_empty, LV_OBJ_FLAG_HIDDEN);
}

/* ---------- 板块 2：电脑信息 ----------
   布局：上面一条状态栏；中间四张环形卡（处理器、内存、显卡、磁盘）；下面两张卡（网络、进程占用）。 */
static void build_pc_tile(lv_obj_t *tile)
{
    /* 状态栏：在线状态、处理器型号、开机时长、电池 */
    lv_obj_t *hero = fn_card(tile, 20, 6, SCR_W - 40, 64, "");
    g_pc_state = label_new(hero, 16, 9, 220, F20, C_DIM, LV_TEXT_ALIGN_LEFT, "连接中…");
    g_pc_up    = label_new(hero, 300, 11, SCR_W - 40 - 16 - 300, F16, C_DIM, LV_TEXT_ALIGN_RIGHT, "");
    g_pc_name  = label_new(hero, 16, 34, 540, F22, C_TEXT, LV_TEXT_ALIGN_LEFT, "--");
    g_pc_bat   = label_new(hero, 560, 38, SCR_W - 40 - 16 - 560, F16, C_DIM, LV_TEXT_ALIGN_RIGHT, "");

    /* 四张环形卡：标题 + 环形百分比 + 两行文字 */
    const int CW = (SCR_W - 40 - 30) / 4, Y2 = 78, H2 = 192, ARC = 96, AX = CW / 2 - ARC / 2, AY = 30;
    lv_obj_t *c;
    c = fn_card(tile, 20, Y2, CW, H2, "处理器");
    g_pc_cpu_arc = fn_arc(c, AX, AY, ARC, &g_pc_cpu_pct, "--");
    g_pc_cpu_l1 = label_new(c, 6, 138, CW - 12, F16, C_TEXT, LV_TEXT_ALIGN_CENTER, "");
    g_pc_cpu_l2 = label_new(c, 6, 162, CW - 12, F16, C_DIM, LV_TEXT_ALIGN_CENTER, "");
    c = fn_card(tile, 20 + CW + 10, Y2, CW, H2, "内存");
    g_pc_mem_arc = fn_arc(c, AX, AY, ARC, &g_pc_mem_pct, "--");
    g_pc_mem_l1 = label_new(c, 6, 138, CW - 12, F16, C_TEXT, LV_TEXT_ALIGN_CENTER, "");
    g_pc_mem_l2 = label_new(c, 6, 162, CW - 12, F16, C_DIM, LV_TEXT_ALIGN_CENTER, "");
    c = fn_card(tile, 20 + (CW + 10) * 2, Y2, CW, H2, "显卡");
    g_pc_gpu_arc = fn_arc(c, AX, AY, ARC, &g_pc_gpu_pct, "--");
    g_pc_gpu_l1 = label_new(c, 6, 138, CW - 12, F16, C_TEXT, LV_TEXT_ALIGN_CENTER, "");
    g_pc_gpu_l2 = label_new(c, 6, 162, CW - 12, F16, C_DIM, LV_TEXT_ALIGN_CENTER, "");
    c = fn_card(tile, 20 + (CW + 10) * 3, Y2, CW, H2, "磁盘读写");
    g_pc_disk_title = lv_obj_get_child(c, 0);           /* 标题，之后改成带盘符的 */
    g_pc_disk_arc = fn_arc(c, AX, AY, ARC, &g_pc_disk_pct, "--");
    g_pc_disk_l1 = label_new(c, 6, 138, CW - 12, F16, C_TEXT, LV_TEXT_ALIGN_CENTER, "");
    g_pc_disk_l2 = label_new(c, 6, 162, CW - 12, F16, C_DIM, LV_TEXT_ALIGN_CENTER, "");

    /* 下面两张卡：网络、进程占用（占满剩下的高度） */
    const int Y3 = Y2 + H2 + 10, H3 = (SCR_H - TOP_H - BOT_H) - Y3 - 6;
    lv_obj_t *cn = fn_card(tile, 20, Y3, 372, H3, "网络");
    g_pc_net_l1 = label_new(cn, 16, 42, 340, F20, C_TEXT, LV_TEXT_ALIGN_LEFT, "");
    g_pc_net_l2 = label_new(cn, 16, 78, 340, F16, C_DIM, LV_TEXT_ALIGN_LEFT, "");
    lv_obj_t *cp = fn_card(tile, 408, Y3, 372, H3, "进程占用");
    g_pc_pcount = label_new(cp, 372 - 16 - 160, 13, 160, F16, C_DIM, LV_TEXT_ALIGN_RIGHT, "");
    for (int i = 0; i < 5; i++) {
        g_pc_pname[i] = label_new(cp, 16, 36 + i * 19, 200, F16, C_TEXT, LV_TEXT_ALIGN_LEFT, "");
        lv_label_set_long_mode(g_pc_pname[i], LV_LABEL_LONG_DOT);     /* 名字太长时用省略号 */
        g_pc_pcpu[i] = label_new(cp, 220, 36 + i * 19, 62, F16, C_TEXT, LV_TEXT_ALIGN_RIGHT, "");
        g_pc_pmem[i] = label_new(cp, 288, 36 + i * 19, 68, F16, C_DIM, LV_TEXT_ALIGN_RIGHT, "");
    }
}

/* 把速度（KiB/s）写成带单位的文字 */
static void fmt_kib(float kib, char *out, int cap)
{
    if (kib >= 1024.0f) snprintf(out, cap, "%.1f MB/s", kib / 1024.0f);
    else snprintf(out, cap, "%.1f KB/s", kib);
}

/* 把速度写成短一点的样子，例如 11.4M/s、497K/s */
static void fmt_kib_short(float kib, char *out, int cap)
{
    if (kib >= 1024.0f) snprintf(out, cap, "%.1fM/s", kib / 1024.0f);
    else snprintf(out, cap, "%.0fK/s", kib);
}

static int pct100(float v)
{
    int p = (int)(v + 0.5f);
    if (p < 0) p = 0;
    if (p > 100) p = 100;
    return p;
}

static void pc_update(void)
{
    if (!g_pc_state) return;
    pc_info_t s;
    pthread_mutex_lock(&g_pc_mu);
    s = g_pc;
    pthread_mutex_unlock(&g_pc_mu);
    char b[96];
    lv_obj_t *arcs[4] = { g_pc_cpu_arc, g_pc_mem_arc, g_pc_gpu_arc, g_pc_disk_arc };
    lv_obj_t *pcts[4] = { g_pc_cpu_pct, g_pc_mem_pct, g_pc_gpu_pct, g_pc_disk_pct };
    lv_obj_t *lines1[4] = { g_pc_cpu_l1, g_pc_mem_l1, g_pc_gpu_l1, g_pc_disk_l1 };
    lv_obj_t *lines2[4] = { g_pc_cpu_l2, g_pc_mem_l2, g_pc_gpu_l2, g_pc_disk_l2 };
    if (!s.online) {
        label_set(g_pc_state, "电脑离线");
        lv_obj_set_style_text_color(g_pc_state, C(C_WARN), 0);
        label_set(g_pc_name, "没有取到电脑的信息");
        label_set(g_pc_up, "");
        label_set(g_pc_bat, "");
        for (int i = 0; i < 4; i++) {
            if (arcs[i]) lv_arc_set_value(arcs[i], 0);
            label_set(pcts[i], "--");
            label_set(lines1[i], "--");
            label_set(lines2[i], "");
        }
        label_set(g_pc_disk_title, "磁盘读写");
        label_set(g_pc_net_l1, "--");
        label_set(g_pc_net_l2, "没有连接到电脑信息的来源（运行配置里的 pc_host）");
        label_set(g_pc_pcount, "");
        for (int i = 0; i < 5; i++) { label_set(g_pc_pname[i], ""); label_set(g_pc_pcpu[i], ""); label_set(g_pc_pmem[i], ""); }
        return;
    }
    /* 状态栏 */
    label_set(g_pc_state, "电脑在线");
    lv_obj_set_style_text_color(g_pc_state, C(C_ON_BD), 0);
    label_set(g_pc_name, s.cpu_name[0] ? s.cpu_name : "--");
    if (s.up_hours >= 48.0f) snprintf(b, sizeof(b), "已开机 %d 天 %d 小时", (int)(s.up_hours / 24.0f), (int)s.up_hours % 24);
    else snprintf(b, sizeof(b), "已开机 %.0f 小时", s.up_hours);
    label_set(g_pc_up, b);
    if (s.has_bat) snprintf(b, sizeof(b), "电池 %.0f%%%s", s.bat_pct, s.bat_plug ? "  接通电源" : "");
    else b[0] = 0;
    label_set(g_pc_bat, b);

    /* 四张环形卡 */
    int cpu = pct100(s.cpu_pct), mem = pct100(s.mem_pct);
    int gpu = s.has_gpu ? pct100(s.gpu_pct) : 0, disk = s.has_disk ? pct100(s.disk_act_pct) : 0;
    if (g_pc_cpu_arc) lv_arc_set_value(g_pc_cpu_arc, cpu);
    if (g_pc_mem_arc) lv_arc_set_value(g_pc_mem_arc, mem);
    if (g_pc_gpu_arc) lv_arc_set_value(g_pc_gpu_arc, gpu);
    if (g_pc_disk_arc) lv_arc_set_value(g_pc_disk_arc, disk);
    snprintf(b, sizeof(b), "%d%%", cpu); label_set(g_pc_cpu_pct, b);
    snprintf(b, sizeof(b), "%d%%", mem); label_set(g_pc_mem_pct, b);
    if (s.has_gpu) { snprintf(b, sizeof(b), "%d%%", gpu); label_set(g_pc_gpu_pct, b); }
    else label_set(g_pc_gpu_pct, "--");
    snprintf(b, sizeof(b), "%d%%", disk); label_set(g_pc_disk_pct, b);

    snprintf(b, sizeof(b), "%.2f GHz  %.0f W", s.cpu_ghz, s.cpu_w); label_set(g_pc_cpu_l1, b);
    if (s.cpu_temp >= 0.0f) snprintf(b, sizeof(b), "%.0fC  %d 核 %d 线程", s.cpu_temp, s.cores, s.lps);
    else snprintf(b, sizeof(b), "%d 核 %d 线程", s.cores, s.lps);
    label_set(g_pc_cpu_l2, b);

    snprintf(b, sizeof(b), "%.1f / %.1f GB", s.mem_used_gb, s.mem_total_gb); label_set(g_pc_mem_l1, b);
    snprintf(b, sizeof(b), "缓存 %.1f GB", s.mem_cache_gb); label_set(g_pc_mem_l2, b);

    if (s.has_gpu) {
        snprintf(b, sizeof(b), "显存 %.1f / %.1f GB", s.gpu_used_gb, s.gpu_total_gb); label_set(g_pc_gpu_l1, b);
        if (s.gpu_temp >= 0.0f) snprintf(b, sizeof(b), "%.0fC  %.0f W", s.gpu_temp, s.gpu_w);
        else snprintf(b, sizeof(b), "%.0f W", s.gpu_w);
        label_set(g_pc_gpu_l2, b);
    } else {
        label_set(g_pc_gpu_l1, "没有显卡信息");
        label_set(g_pc_gpu_l2, "");
    }

    if (s.has_disk) {
        char rd[24], wr[24];
        fmt_kib_short(s.disk_rd_kib, rd, sizeof(rd));
        fmt_kib_short(s.disk_wr_kib, wr, sizeof(wr));
        snprintf(b, sizeof(b), "读 %s 写 %s", rd, wr); label_set(g_pc_disk_l1, b);
        if (s.disk_temp >= 0.0f) snprintf(b, sizeof(b), "%.0fC  共 %.0f GB", s.disk_temp, s.disk_size_gb);
        else snprintf(b, sizeof(b), "共 %.0f GB", s.disk_size_gb);
        label_set(g_pc_disk_l2, b);
        if (s.disk_vol[0]) snprintf(b, sizeof(b), "磁盘 %s", s.disk_vol);
        else snprintf(b, sizeof(b), "磁盘读写");
        label_set(g_pc_disk_title, b);
    } else {
        label_set(g_pc_disk_l1, "没有磁盘信息");
        label_set(g_pc_disk_l2, "");
        label_set(g_pc_disk_title, "磁盘读写");
    }

    /* 网络和进程 */
    if (s.has_net) {
        char rx[24], tx[24];
        fmt_kib(s.net_rx_kib, rx, sizeof(rx));
        fmt_kib(s.net_tx_kib, tx, sizeof(tx));
        snprintf(b, sizeof(b), "收 %s   发 %s", rx, tx); label_set(g_pc_net_l1, b);
        if (s.net_link_mbps >= 1000.0f) snprintf(b, sizeof(b), "%s  链路 %.1f Gbps", s.net_name, s.net_link_mbps / 1000.0f);
        else snprintf(b, sizeof(b), "%s  链路 %.0f Mbps", s.net_name, s.net_link_mbps);
        label_set(g_pc_net_l2, b);
    } else {
        label_set(g_pc_net_l1, "没有网卡信息");
        label_set(g_pc_net_l2, "");
    }
    snprintf(b, sizeof(b), "共 %d 个进程", s.nproc); label_set(g_pc_pcount, b);
    for (int i = 0; i < 5; i++) {
        if (i < s.ntop && s.top[i].name[0]) {
            label_set(g_pc_pname[i], s.top[i].name);
            snprintf(b, sizeof(b), "%.1f%%", s.top[i].cpu); label_set(g_pc_pcpu[i], b);
            if (s.top[i].mem_mb >= 1024.0f) snprintf(b, sizeof(b), "%.1f GB", s.top[i].mem_mb / 1024.0f);
            else if (s.top[i].mem_mb >= 0.5f) snprintf(b, sizeof(b), "%.0f MB", s.top[i].mem_mb);
            else snprintf(b, sizeof(b), "--");          /* 系统进程的内存有时不计入，显示为 0 */
            label_set(g_pc_pmem[i], b);
        } else {
            label_set(g_pc_pname[i], "");
            label_set(g_pc_pcpu[i], "");
            label_set(g_pc_pmem[i], "");
        }
    }
}

/* 在一段 JSON 文本里找 "key": 后面的值（数字或字符串），拷到 out。NAS 监控数据的解析用它 */
static int json_find_str(const char *s, const char *key, char *out, int cap)
{
    const char *p = strstr(s, key);
    if (!p) return 0;
    p += strlen(key);
    while (*p && *p != ':' && *p != '"') p++;
    if (*p == ':') { p++; while (*p == ' ') p++; }
    if (*p == '"') {
        p++;
        int i = 0;
        while (*p && *p != '"' && i < cap - 1) out[i++] = *p++;
        out[i] = 0;
        return 1;
    }
    int i = 0;
    while ((*p >= '0' && *p <= '9') || *p == '.' || *p == '-') { if (i < cap - 1) out[i++] = *p; p++; }
    out[i] = 0;
    return i > 0;
}

/* 后台线程取电脑信息：HTTP 同步阻塞（最坏 5 秒超时），不能放在主线程的定时器里，
   否则这台机器上界面会卡住。所以用独立线程取数据，主线程只负责显示。 */
static volatile int g_pc_stop;

/* ---------- 解析电脑信息来源返回的 JSON ----------
   返回是 JSON-RPC，真正的数据在 result.content[0].text 里，是一个带转义的 JSON 字符串。
   先把整份返回里的 \" 和 \\ 还原，数据部分就成了普通的 JSON，再用下面几个小函数按层取值。 */
static const char *jws(const char *p)
{
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    return p;
}

/* 返回从 p 开始的一个完整 JSON 值之后的位置 */
static const char *jv_end(const char *p)
{
    p = jws(p);
    if (*p == '"') {
        p++;
        while (*p && *p != '"') { if (*p == '\\' && p[1]) p++; p++; }
        return *p ? p + 1 : NULL;
    }
    if (*p == '{' || *p == '[') {
        int depth = 0;
        while (*p) {
            if (*p == '"') { p = jv_end(p); if (!p) return NULL; continue; }
            if (*p == '{' || *p == '[') depth++;
            else if (*p == '}' || *p == ']') { if (--depth == 0) return p + 1; }
            p++;
        }
        return NULL;
    }
    while (*p && *p != ',' && *p != '}' && *p != ']') p++;
    return p;
}

/* 在对象 obj（指向 '{'）的顶层找键 key，返回它的值的起始位置；没有返回 NULL */
static const char *jobj_get(const char *obj, const char *key)
{
    if (!obj) return NULL;
    int klen_want = (int)strlen(key);
    const char *p = jws(obj);
    if (*p != '{') return NULL;
    p = jws(p + 1);
    while (*p == '"') {
        const char *ks = p + 1;
        int klen = 0;
        while (ks[klen] && ks[klen] != '"') klen++;
        p = jv_end(p);
        if (!p) return NULL;
        p = jws(p);
        if (*p != ':') return NULL;
        p = jws(p + 1);
        if (klen == klen_want && memcmp(ks, key, klen) == 0) return p;
        p = jv_end(p);
        if (!p) return NULL;
        p = jws(p);
        if (*p != ',') return NULL;
        p = jws(p + 1);
    }
    return NULL;
}

/* 取数字。没有这个键，或者值是 null 时返回 0 */
static int jnum(const char *obj, const char *key, float *out)
{
    const char *v = jobj_get(obj, key);
    if (!v || *v == 'n') return 0;
    *out = (float)atof(v);
    return 1;
}

/* 取字符串，拷到 out（去掉两头的引号） */
static int jstr(const char *obj, const char *key, char *out, int cap)
{
    const char *v = jobj_get(obj, key);
    if (!v || *v != '"') return 0;
    v++;
    int o = 0;
    while (*v && *v != '"' && o < cap - 1) out[o++] = *v++;
    out[o] = 0;
    return 1;
}

/* 数组的第一个元素；空数组或没有这个键时返回 NULL */
static const char *jarr_first(const char *obj, const char *key)
{
    const char *v = jobj_get(obj, key);
    if (!v || *v != '[') return NULL;
    v = jws(v + 1);
    return *v == ']' ? NULL : v;
}

/* 数组里 p 所指元素的下一个元素；p 是最后一个时返回 NULL */
static const char *jarr_next(const char *p)
{
    p = jws(jv_end(p));
    if (*p != ',') return NULL;
    return jws(p + 1);
}

/* 把返回里的转义还原到 out */
static int pc_unescape(const char *src, int n, char *out, int cap)
{
    int o = 0;
    for (int i = 0; i < n && o < cap - 1; i++) {
        if (src[i] == '\\' && i + 1 < n && (src[i + 1] == '"' || src[i + 1] == '\\')) out[o++] = src[++i];
        else out[o++] = src[i];
    }
    out[o] = 0;
    return o;
}

/* 还原后的文本里，数据 JSON 的起点（指向 '{'）；找不到返回 NULL。
   数据在 "text" 的值里，是个字符串，所以冒号后面先是这个字符串的引号，再是数据的 '{' */
static const char *pc_data(const char *flat)
{
    const char *t = strstr(flat, "\"text\":");
    if (!t) return NULL;
    const char *d = jws(t + 7);
    if (*d == '"') d = jws(d + 1);
    return *d == '{' ? d : NULL;
}

static void pc_fetch(void)   /* 仅后台线程调用：取数据并解析，结果写到 g_pc */
{
    static char raw[8192], flat[8192];
    pc_info_t t;
    memset(&t, 0, sizeof(t));
    t.cpu_temp = t.gpu_temp = t.disk_temp = -1.0f;
    int n = xz_pc_call("pc__get_overview", "{}", raw, sizeof(raw));
    int ok = 0;
    if (n > 0 && pc_unescape(raw, n, flat, sizeof(flat)) > 0) {
        const char *ov = pc_data(flat);
        const char *cpu = jobj_get(ov, "cpu"), *mem = jobj_get(ov, "memory");
        ok = cpu && mem;
        float v;
        if (ok) {
            jstr(cpu, "name", t.cpu_name, sizeof(t.cpu_name));
            jnum(cpu, "usagePercent", &t.cpu_pct);
            if (jnum(cpu, "clockMHz", &v)) t.cpu_ghz = v / 1000.0f;
            jnum(cpu, "packageWatts", &t.cpu_w);
            if (jnum(cpu, "packageCelsius", &v)) t.cpu_temp = v;
            if (jnum(cpu, "cores", &v)) t.cores = (int)v;
            if (jnum(cpu, "logicalProcessors", &v)) t.lps = (int)v;
            jnum(ov, "uptimeHours", &t.up_hours);
            jnum(mem, "usedPercent", &t.mem_pct);
            if (jnum(mem, "usedMiB", &v)) t.mem_used_gb = v / 1024.0f;
            if (jnum(mem, "totalMiB", &v)) t.mem_total_gb = v / 1024.0f;
            if (jnum(mem, "cachedMiB", &v)) t.mem_cache_gb = v / 1024.0f;
            if (jnum(jobj_get(ov, "processes"), "count", &v)) t.nproc = (int)v;

            const char *g = jarr_first(ov, "gpus");
            if (g) {
                t.has_gpu = 1;
                jnum(g, "usagePercent", &t.gpu_pct);
                if (jnum(g, "dedicatedUsedMiB", &v)) t.gpu_used_gb = v / 1024.0f;
                if (jnum(g, "dedicatedTotalMiB", &v)) t.gpu_total_gb = v / 1024.0f;
                jnum(g, "watts", &t.gpu_w);
                if (jnum(g, "celsius", &v)) t.gpu_temp = v;
            }

            const char *d = jarr_first(ov, "disks");
            if (d) {
                t.has_disk = 1;
                jnum(d, "sizeGiB", &t.disk_size_gb);
                jnum(d, "activePercent", &t.disk_act_pct);
                jnum(d, "readKiBps", &t.disk_rd_kib);
                jnum(d, "writeKiBps", &t.disk_wr_kib);
                if (jnum(d, "celsius", &v)) t.disk_temp = v;
                int o = 0;                                     /* 盘符："volumes":["C:","D:"] */
                for (const char *e = jarr_first(d, "volumes"); e && *e == '"'; e = jarr_next(e)) {
                    const char *q = e + 1;
                    while (*q && *q != '"' && o < (int)sizeof(t.disk_vol) - 2) t.disk_vol[o++] = *q++;
                    if (o < (int)sizeof(t.disk_vol) - 2 && q != e + 1) t.disk_vol[o++] = ' ';
                }
                t.disk_vol[o] = 0;
            }

            /* 网卡：在不是虚拟的网卡里选流量最大的一块；都是虚拟的就取第一块 */
            const char *best = NULL, *first = NULL;
            float best_traffic = -1.0f;
            for (const char *a = jarr_first(ov, "networkAdapters"); a && *a == '{'; a = jarr_next(a)) {
                if (!first) first = a;
                char kind[16] = "";
                float rx = 0.0f, tx = 0.0f;
                jstr(a, "kind", kind, sizeof(kind));
                jnum(a, "receiveKiBps", &rx);
                jnum(a, "sendKiBps", &tx);
                if (strcmp(kind, "virtual") != 0 && rx + tx > best_traffic) { best = a; best_traffic = rx + tx; }
            }
            if (!best) best = first;
            if (best) {
                t.has_net = 1;
                jstr(best, "name", t.net_name, sizeof(t.net_name));
                jnum(best, "linkMbps", &t.net_link_mbps);
                jnum(best, "receiveKiBps", &t.net_rx_kib);
                jnum(best, "sendKiBps", &t.net_tx_kib);
            }

            const char *bat = jarr_first(ov, "batteries");
            if (bat) {
                t.has_bat = 1;
                jnum(bat, "percent", &t.bat_pct);
                const char *plug = jobj_get(bat, "pluggedIn");
                t.bat_plug = plug && *plug == 't';
            }
        }
    }
    if (ok) {                                                 /* 进程占用排在电脑在线时才取 */
        n = xz_pc_call("pc__list_processes", "{\"sortBy\":\"cpu\",\"limit\":5,\"byName\":true}", raw, sizeof(raw));
        if (n > 0 && pc_unescape(raw, n, flat, sizeof(flat)) > 0) {
            for (const char *p = jarr_first(pc_data(flat), "programs"); p && *p == '{' && t.ntop < 5; p = jarr_next(p)) {
                pc_proc_t *e = &t.top[t.ntop];
                if (jstr(p, "name", e->name, sizeof(e->name))) {
                    jnum(p, "cpuPercent", &e->cpu);
                    jnum(p, "memoryMiB", &e->mem_mb);
                    t.ntop++;
                }
            }
        }
    }
    t.online = ok;
    pthread_mutex_lock(&g_pc_mu);
    g_pc = t;
    pthread_mutex_unlock(&g_pc_mu);
}

static void *pc_worker(void *arg)
{
    (void)arg;
    while (!g_pc_stop) {
        pc_fetch();
        /* 电脑信息页显示着的时候 3 秒取一次，否则 30 秒取一次，减少对数据来源的请求。
           电脑离线时 10 秒试一次，免得请求堆在数据来源上 */
        int slices = (page_kind() == PK_PC) ? 30 : 300;
        pthread_mutex_lock(&g_pc_mu);
        if (!g_pc.online && slices < 100) slices = 100;
        pthread_mutex_unlock(&g_pc_mu);
        for (int i = 0; i < slices && !g_pc_stop; i++) usleep(100000);
    }
    return NULL;
}

static void timer_pc(lv_timer_t *t)
{
    LV_UNUSED(t);
    if (page_kind() != PK_PC) return;   /* 只在电脑信息页可见时刷新，省开销 */
    pc_update();               /* 数据由 pc_worker 后台线程每 3s 拉取，主线程只渲染 */
}

/* ---------- 板块：对话 ----------
   原厂桌面被替身程序顶替后，对话界面由这里绘制（只在替身模式下才有这一页）。
   左边是表情：沿用原厂的圆环眼睛、两个白色高光和粉色腮红，整体缩小；右边是对话记录。
   数据来源：
     小智的回复   替身程序转交的消息（消息队列 /xzui_mq，见 src/xzstub/xzstub.c）
     我说的话     小智日志里的 STT 行（见 dlg_log_line）
     表情         替身程序转交的 M 消息
     对话状态     /tmp/sair_state.json（见 poll_state）
   对话开始时自动切到这一页，对话结束 3 秒后回到原来的页面。 */
#define DLG_MAX     12                    /* 最多保留几条记录 */
#define DLG_LEN     240                   /* 每条记录最多多少字节 */
#define DLG_MQ      "/xzui_mq"
#define DLG_MQ_SIZE 1200
#define DLG_W       456                   /* 对话记录区域的宽度 */
#define DLG_MAX_W   380                   /* 一条记录最宽多少像素，超过就换行 */
#define DLG_BACK_MS 3000                  /* 对话结束后多久回到原来的页面 */
#define DLG_WAIT_MS 4000                  /* 按对话键后多久小智还没开始对话，就退回原来的页面 */
#define DLG_EOL_MS  (10u * 60u * 1000u)   /* 距离上一次对话结束超过这么久，再开始对话时清空记录 */
static mqd_t g_dlg_mq = (mqd_t)-1;
static int g_dlg_n;                       /* 现有几条记录 */
static char g_dlg_text[DLG_MAX][DLG_LEN];
static unsigned char g_dlg_ai[DLG_MAX];   /* 1 = 小智的回复，0 = 我说的话 */
static int g_dlg_dirty;                   /* 记录有变化，需要重新显示 */
static int g_dlg_emotion = -1;            /* 小智最新的表情编号 */
static lv_obj_t *g_dlg_log;               /* 对话记录的容器（内容多时可以上下滚动） */
static lv_obj_t *g_dlg_state_lbl;         /* 状态文字 */
static int g_dlg_return = -1;             /* 对话开始前停在哪一页 */
static uint32_t g_dlg_end_ms;             /* 最近一次对话结束的时刻 */
static uint32_t g_dlg_back_ms;            /* 到这个时刻回到原来的页面（0 表示不用回去） */
static uint32_t g_dlg_wait_ms;            /* 按了对话键、正在等小智开始对话的时刻（0 表示没有在等） */

static void dlg_page_go(int idx)
{
    if (!g_tv || idx < 0 || idx >= g_npages) return;
    lv_obj_set_tile_id(g_tv, idx, 0, LV_ANIM_OFF);    /* 切页后会触发 on_tile_changed，由它更新页码和顶栏 */
}

static void dlg_open_mq(void)
{
    struct mq_attr attr;
    if (g_dlg_mq != (mqd_t)-1) return;
    memset(&attr, 0, sizeof(attr));
    attr.mq_maxmsg = 32;
    attr.mq_msgsize = DLG_MQ_SIZE;
    g_dlg_mq = mq_open(DLG_MQ, O_RDONLY | O_CREAT | O_NONBLOCK, 0666, &attr);
    printf("dialog mq=%d errno=%d\n", (int)g_dlg_mq, errno);
}

/* 添加一条记录。小智的一句话是分几次逐步变长发来的：新内容和最后一条记录的开头相同，就更新最后一条 */
static void dlg_add(int ai, const char *text)
{
    if (!text[0]) return;
    if (ai && g_dlg_n > 0 && g_dlg_ai[g_dlg_n - 1]) {
        char *last = g_dlg_text[g_dlg_n - 1];
        if (strncmp(text, last, strlen(last)) == 0) {
            snprintf(last, DLG_LEN, "%s", text);
            g_dlg_dirty = 1;
            return;
        }
    }
    if (g_dlg_n >= DLG_MAX) {              /* 记录满了：去掉最早的一条 */
        memmove(g_dlg_text[0], g_dlg_text[1], sizeof(g_dlg_text[0]) * (DLG_MAX - 1));
        memmove(g_dlg_ai, g_dlg_ai + 1, DLG_MAX - 1);
        g_dlg_n = DLG_MAX - 1;
    }
    snprintf(g_dlg_text[g_dlg_n], DLG_LEN, "%s", text);
    g_dlg_ai[g_dlg_n] = (unsigned char)ai;
    g_dlg_n++;
    g_dlg_dirty = 1;
}

/* 把全部记录显示出来：小智的回复靠左，我说的话靠右，并滚动到最下面 */
static void dlg_render(void)
{
    if (!g_dlg_log) return;
    lv_obj_clean(g_dlg_log);
    int y = 0;
    for (int i = 0; i < g_dlg_n; i++) {
        int ai = g_dlg_ai[i];
        lv_obj_t *lbl = label_new(g_dlg_log, 0, y, 0, F20, C_TEXT, LV_TEXT_ALIGN_LEFT, g_dlg_text[i]);
        lv_obj_set_style_bg_color(lbl, C(ai ? 0x1C1C22 : 0x11475C), 0);   /* 小智的话：深灰玻璃；我说的话：青色玻璃 */
        lv_obj_set_style_bg_opa(lbl, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(lbl, 14, 0);
        lv_obj_set_style_pad_all(lbl, 10, 0);
        if (!ai) {                         /* 我说的话加一圈强调色的边线 */
            lv_obj_set_style_border_color(lbl, C(C_CYAN), 0);
            lv_obj_set_style_border_width(lbl, 1, 0);
            lv_obj_set_style_border_opa(lbl, LV_OPA_50, 0);
        }
        lv_obj_update_layout(lbl);
        int w = (int)lv_obj_get_width(lbl);
        if (w > DLG_MAX_W) {               /* 太长：限定宽度，自动换行 */
            lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
            lv_obj_set_width(lbl, DLG_MAX_W);
            lv_obj_update_layout(lbl);
            w = DLG_MAX_W;
        }
        int h = (int)lv_obj_get_height(lbl);
        lv_obj_set_x(lbl, ai ? 0 : DLG_W - w);
        y += h + 8;
    }
    if (y > 0) lv_obj_scroll_to_y(g_dlg_log, LV_COORD_MAX, LV_ANIM_OFF);
}

/* 读取替身程序转交来的消息 */
static void dlg_poll_mq(void)
{
    if (g_dlg_mq == (mqd_t)-1) dlg_open_mq();
    if (g_dlg_mq == (mqd_t)-1) return;
    char buf[DLG_MQ_SIZE];
    for (int i = 0; i < 16; i++) {
        ssize_t n = mq_timedreceive(g_dlg_mq, buf, sizeof(buf), NULL, NULL);
        if (n <= 0) break;                 /* 队列是空的 */
        buf[n < (ssize_t)sizeof(buf) ? n : (ssize_t)sizeof(buf) - 1] = '\0';
        if (buf[0] == 'T') dlg_add(1, buf + 1);
        else if (buf[0] == 'M') g_dlg_emotion = atoi(buf + 1);
    }
}

/* 从小智的日志里取"我说的话"。日志里的格式是：[时间][I][PROTO] STT  text='几句话' */
static void dlg_log_line(char *ln)
{
    if (!strstr(ln, "STT")) return;
    const char *a = strstr(ln, "text='");
    if (!a) return;
    a += 6;
    const char *b = strrchr(a, '\'');
    if (!b || b <= a) return;
    char text[DLG_LEN];
    size_t n = (size_t)(b - a);
    if (n >= sizeof(text)) n = sizeof(text) - 1;
    memcpy(text, a, n);
    text[n] = '\0';
    if (!strcmp(text, "智伴智伴")) return;         /* 用唤醒词唤醒时，识别结果就是唤醒词，不显示 */
    dlg_add(0, text);
}

static void dlg_set_state(const char *st)
{
    const char *cn = st;
    if (!strcmp(st, "Idle")) cn = "空闲";
    else if (!strcmp(st, "Connecting")) cn = "连接中";
    else if (!strcmp(st, "Listening")) cn = "正在聆听";
    else if (!strcmp(st, "Speaking")) cn = "正在说话";
    else if (!strcmp(st, "Starting") || !strcmp(st, "Activating")) cn = "启动中";
    else if (!strcmp(st, "Cleaning")) cn = "对话结束";
    label_set(g_dlg_state_lbl, cn);
}

/* 对话开始：切到对话页。对话结束：过一会儿回到原来的页面 */
static void dlg_session(int active)
{
    uint32_t now = now_ms();
    if (active) {
        g_dlg_wait_ms = 0;
        g_dlg_back_ms = 0;
        sheet_close();                      /* 对话界面盖不住二级界面，所以先把它关掉 */
        if (g_dlg_end_ms && now - g_dlg_end_ms > DLG_EOL_MS) {   /* 上一次对话是很久以前的：清空记录 */
            g_dlg_n = 0;
            g_dlg_dirty = 1;
        }
        if (page_kind() != PK_DLG) {
            g_dlg_return = g_page;
            dlg_page_go(page_of(PK_DLG));
        }
        if (g_screen_off) screen_backlight(1);
    } else {
        g_dlg_end_ms = now;
        g_dlg_back_ms = now + DLG_BACK_MS;
    }
    g_act_ms = now;                        /* 对话期间不要息屏 */
}

/* 按了对话键：先切到对话页，等小智开始对话 */
static void dlg_wait_start(void)
{
    sheet_close();
    g_dlg_wait_ms = now_ms();
    g_dlg_back_ms = 0;
    if (page_kind() != PK_DLG) {
        g_dlg_return = g_page;
        dlg_page_go(page_of(PK_DLG));
    }
    label_set(g_dlg_state_lbl, "正在唤醒小智");
}

static void timer_dialog(lv_timer_t *t)
{
    LV_UNUSED(t);
    uint32_t now = now_ms();
    dlg_poll_mq();
    if (g_dlg_dirty) { g_dlg_dirty = 0; dlg_render(); }
    if (g_dlg_wait_ms && !g_sess_active && now - g_dlg_wait_ms >= DLG_WAIT_MS) {
        /* 按了对话键，小智却没有开始对话：提示之后回到原来的页面 */
        g_dlg_wait_ms = 0;
        label_set(g_dlg_state_lbl, "小智没有回应");
        g_dlg_back_ms = now + 1500;
    }
    if (g_dlg_back_ms && (int32_t)(now - g_dlg_back_ms) >= 0) {
        g_dlg_back_ms = 0;
        if (page_kind() == PK_DLG && g_dlg_return >= 0 && g_dlg_return != g_page) dlg_page_go(g_dlg_return);
    }
}

/* 一只眼睛：粗的圆环，底部留一个缺口。高光和腮红是几个圆形和圆角矩形 */
static void eye_new(lv_obj_t *parent, int cx, int cy, int r)
{
    lv_obj_t *arc = lv_arc_create(parent);
    lv_obj_remove_style_all(arc);
    lv_obj_set_pos(arc, cx - r, cy - r);
    lv_obj_set_size(arc, 2 * r, 2 * r);
    lv_arc_set_bg_angles(arc, 120, 60);
    lv_arc_set_range(arc, 0, 100);
    lv_arc_set_value(arc, 0);              /* 只画底色的圆环，不画表示数值的那一段 */
    lv_obj_set_style_arc_color(arc, C(C_CYAN), LV_PART_MAIN);
    lv_obj_set_style_arc_width(arc, 14, LV_PART_MAIN);
    lv_obj_set_style_arc_rounded(arc, true, LV_PART_MAIN);
    lv_obj_set_style_arc_opa(arc, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(arc, LV_OPA_TRANSP, LV_PART_KNOB);
    lv_obj_set_style_pad_all(arc, 0, LV_PART_KNOB);
    lv_obj_clear_flag(arc, LV_OBJ_FLAG_CLICKABLE);
    box_new(parent, cx - 3, cy - 27, 30, 30, 0xFFFFFF, LV_RADIUS_CIRCLE);      /* 大的高光，偏右上 */
    box_new(parent, cx - 19, cy + 7, 13, 13, 0xFFFFFF, LV_RADIUS_CIRCLE);      /* 小的高光，偏左下 */
    for (int side = -1; side <= 1; side += 2) {                              /* 外侧的两条腮红 */
        box_new(parent, cx + side * (r + 10) - 4, cy - 14, 7, 28, 0xFF375F, 4);
        box_new(parent, cx + side * (r + 23) - 4, cy - 14, 7, 28, 0xFF375F, 4);
    }
}

static void build_dialog_tile(lv_obj_t *tile)
{
    g_dlg_log = NULL;
    g_dlg_state_lbl = NULL;
    eye_new(tile, 96, 112, 46);
    eye_new(tile, 226, 112, 46);
    g_dlg_state_lbl = label_new(tile, 16, 204, 290, F20, C_TEXT, LV_TEXT_ALIGN_CENTER, "空闲");
    label_new(tile, 16, 262, 290, F16, C_DIM, LV_TEXT_ALIGN_CENTER,
              "说「智伴智伴」或按顶部的对话键\n开始和小智说话。\n对话时再按一次对话键结束对话。");
    g_dlg_log = box_new(tile, 324, 4, DLG_W, SCR_H - TOP_H - BOT_H - 8, 0, 0);
    lv_obj_add_flag(g_dlg_log, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(g_dlg_log, LV_SCROLLBAR_MODE_OFF);
    dlg_render();
}

/* ================= 原厂服务调用 =================
 * 设备上很多功能（Wi-Fi、呼吸灯、音量、大音量模式）是由几个常驻的原厂服务完成的，例如 wifiNetd、
 * mqtt_custom_server、msg_server。原厂的接口库自己不做这些事，只是把参数打包后发给它们：
 *   通过本地套接字连接 /tmp/service/<服务名>，发送 16 字节的命令头 [命令码, 是否需要回复, 0, 内容长度]，
 *   后面跟着内容；需要回复时，对方先回一个 16 字节的头（第 4 个数是内容的长度），后面跟着内容。
 * xzui 加载不了原厂的接口库，所以按同样的格式自己发送（"音量"一节早就这样做了）。
 * 对方最长要 1 秒才回复（或者不回复），所以可能很慢的命令都放在后台线程里发。 */
static pthread_mutex_t g_svc_mu = PTHREAD_MUTEX_INITIALIZER;    /* 同一个服务一次只发一条命令 */

/* 给原厂服务 svc 发一条命令。成功时返回回复内容的字节数（不需要回复时是 0），失败返回 -1 */
static int svc_call(const char *svc, uint32_t cmd, int need_reply, const void *body, int body_len,
                    void *rep, int rep_max)
{
    struct sockaddr_un a;
    char local[48];
    uint32_t head[4], rh[4];
    int fd, rc = -1;
    snprintf(local, sizeof(local), "/tmp/service/%s_%d", svc, (int)getpid());   /* 本端的地址，和原厂的做法相同 */
    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    pthread_mutex_lock(&g_svc_mu);
    memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX;
    snprintf(a.sun_path, sizeof(a.sun_path), "%s", local);
    unlink(a.sun_path);
    if (bind(fd, (struct sockaddr *)&a, (socklen_t)(strlen(a.sun_path) + 2)) != 0) goto out;
    snprintf(a.sun_path, sizeof(a.sun_path), "/tmp/service/%s", svc);
    if (connect(fd, (struct sockaddr *)&a, (socklen_t)(strlen(a.sun_path) + 2)) != 0) goto out;
    head[0] = cmd;
    head[1] = (uint32_t)(need_reply ? 1 : 0);
    head[2] = 0;
    head[3] = (uint32_t)body_len;
    if (vol_wr(fd, head, sizeof(head)) != 0) goto out;
    if (body_len > 0 && vol_wr(fd, body, body_len) != 0) goto out;
    rc = 0;
    if (need_reply) {
        if (vol_rd(fd, rh, sizeof(rh)) != 0) { rc = -1; goto out; }
        if (rh[3] > (uint32_t)rep_max) { rc = -1; goto out; }
        if (rh[3] > 0 && vol_rd(fd, rep, (int)rh[3]) != 0) { rc = -1; goto out; }
        rc = (int)rh[3];
    }
out:
    close(fd);
    unlink(local);
    pthread_mutex_unlock(&g_svc_mu);
    return rc;
}

/* ================= Wi-Fi =================
 * 由原厂服务 wifiNetd 负责。命令码和数据的排列方式取自原厂接口库 libwifi_client.so 的反汇编。
 * 连上一个新网络并取得地址后，wifiNetd 会自己把它保存下来，重启后自动连接，所以保存这件事不用 xzui 操心。
 * wifiNetd 收到命令后要处理完才回复，所以命令都在后台线程 wf_worker 里发，界面线程只读它准备好的数据。 */
#define WF_SVC "wifiNetd"
#define WF_CMD_INFO    0x3f4    /* 当前连接的信息：回复 112 字节 */
#define WF_CMD_SCAN    0x3f2    /* 开始扫描：内容是文字 "0" */
#define WF_CMD_RESULTS 0x3f5    /* 取扫描结果：回复 0x904 字节（最多 32 条，每条 72 字节，最后是条数） */
#define WF_CMD_NETS    0x3fb    /* 已保存的网络：回复 0x704 字节（最多 16 条，每条 112 字节，最后是条数） */
#define WF_CMD_FORGET  0x3ec    /* 删除一个已保存的网络：内容是网络编号的文字 */
#define WF_CMD_CONNECT 0x3ed    /* 连接：内容 92 字节 = 网络名 40 + 密码 40 + 认证方式 + 网络编号 + 0 */
#define WF_SSID 40
#define WF_SCAN_WAIT_US 3000000  /* 发出扫描命令后等多久再取结果（实测扫描不到 2 秒完成） */
#define WF_JOIN_SECS 30          /* 连接一个网络最多等多久（秒） */
typedef struct {
    char ssid[WF_SSID];
    int auth;          /* 0 开放网络，1 WEP，2 WPA/WPA2 密码，3 企业级认证 */
    int level;         /* 信号强度（dBm，数值越大越强）；保存过但不在附近的网络为 0 */
    int netid;         /* 保存过的网络在设备上的编号；没有保存时为 -1 */
} wf_ap_t;
typedef struct {
    int netid;         /* 连接保存过的网络：它的编号（不小于 0）；连接新的网络：-1 */
    char ssid[WF_SSID], psk[64];
    int auth;
} wf_req_t;
static wf_ap_t g_wf_ap[WF_MAX];      /* 附近的网络（信号从强到弱），后面是保存过但不在附近的 */
static int g_wf_nap;
static wf_req_t g_wf_req;
static char g_wf_ssid[WF_SSID], g_wf_ip[20], g_wf_target[WF_SSID];  /* 当前连接的网络名、地址；正在连接或刚连接过的网络名 */
static int g_wf_st;                  /* wifiNetd 报告的连接状态：5 表示已经连上并取得了地址 */
static int g_wf_netid;               /* 当前连接的网络编号，没有时为 -1 */
static int g_wf_busy;                /* 0 空闲，1 正在扫描，2 正在连接 */
static int g_wf_res;                 /* 最近一次连接的结果：0 还没有结果，1 连上了，2 失败，3 密码可能不对 */
static int g_wf_gen;                 /* 上面的数据每改变一次加 1，界面发现它变了就重新读取 */
static int g_wf_cmd;                 /* 界面交给后台线程的事：0 没有，1 扫描，2 连接（见 g_wf_req），3 删除 g_wf_req 里的网络 */
static int g_wf_fast;                /* 1：Wi-Fi 列表正开着，要勤查当前连接 */
static pthread_mutex_t g_wf_mu = PTHREAD_MUTEX_INITIALIZER;

static int wf_get_int(const unsigned char *p) { int v; memcpy(&v, p, 4); return v; }
static void wf_put_int(unsigned char *p, int v) { memcpy(p, &v, 4); }
/* 从原厂服务回复的不定长字段里取一个字符串（不足的部分补 0）。不能显示的字符换成问号 */
static void wf_get_str(char *dst, int n, const unsigned char *p)
{
    int i = 0;
    while (i < n - 1 && p[i]) { dst[i] = (p[i] < 0x20 || p[i] == 0x7f) ? '?' : (char)p[i]; i++; }
    dst[i] = '\0';
}

/* 查询当前连接的是哪个网络（仅后台线程） */
static void wf_do_status(void)
{
    unsigned char b[0x70];
    char ssid[WF_SSID], ip[20];
    int ok = svc_call(WF_SVC, WF_CMD_INFO, 1, NULL, 0, b, sizeof(b)) == 0x70;
    int st = ok ? wf_get_int(b + 4) : 0, netid = ok ? wf_get_int(b) : -1;
    ssid[0] = ip[0] = '\0';
    if (ok) { wf_get_str(ssid, sizeof(ssid), b + 0x1c); wf_get_str(ip, sizeof(ip), b + 0x5c); }
    pthread_mutex_lock(&g_wf_mu);
    if (strcmp(ssid, g_wf_ssid) || strcmp(ip, g_wf_ip) || st != g_wf_st || netid != g_wf_netid) g_wf_gen++;
    snprintf(g_wf_ssid, sizeof(g_wf_ssid), "%s", ssid);
    snprintf(g_wf_ip, sizeof(g_wf_ip), "%s", ip);
    g_wf_st = st;
    g_wf_netid = netid;
    pthread_mutex_unlock(&g_wf_mu);
}

/* wifiNetd 对"开始扫描、连接、删除网络"这类命令的回复：出错时回复的第一个字节不是 0
   （扫描成功时回复的内容是空的） */
static int wf_ok(int r, const unsigned char *b)
{
    return r >= 0 && (r < 1 || b[0] == 0);
}

/* 在已保存网络的回复里找出网络名是 ssid 的那一条，返回它的编号；没有保存过时返回 -1 */
static int wf_saved_netid(const unsigned char *n, int nnets, const char *ssid)
{
    for (int k = 0; k < nnets; k++) {
        char s[WF_SSID];
        wf_get_str(s, sizeof(s), n + k * 112 + 4);
        if (!strcmp(s, ssid)) return wf_get_int(n + k * 112);
    }
    return -1;
}

/* 扫描附近的网络，并和保存过的网络合并成一张列表（仅后台线程） */
static void wf_do_scan(void)
{
    static unsigned char b[0x904], n[0x704];      /* 两块回复缓冲比较大，不放在栈上 */
    wf_ap_t ap[WF_MAX];
    int nap = 0, nres = 0, nnets = 0;
    pthread_mutex_lock(&g_wf_mu);
    g_wf_busy = 1;
    g_wf_gen++;
    pthread_mutex_unlock(&g_wf_mu);
    if (wf_ok(svc_call(WF_SVC, WF_CMD_SCAN, 1, "0", 1, b, 1), b)) {
        usleep(WF_SCAN_WAIT_US);
        if (svc_call(WF_SVC, WF_CMD_RESULTS, 1, NULL, 0, b, sizeof(b)) == 0x904) nres = wf_get_int(b + 0x900);
    }
    if (svc_call(WF_SVC, WF_CMD_NETS, 1, NULL, 0, n, sizeof(n)) == 0x704) nnets = wf_get_int(n + 0x700);
    if (nres < 0) nres = 0;
    if (nres > 32) nres = 32;
    if (nnets < 0) nnets = 0;
    if (nnets > 16) nnets = 16;
    for (int j = 0; j < nres; j++) {
        const unsigned char *r = b + j * 72;
        char ssid[WF_SSID];
        wf_get_str(ssid, sizeof(ssid), r);
        int netid = wf_saved_netid(n, nnets, ssid);
        int slot = -1;
        if (nap < WF_MAX) slot = nap++;
        else if (netid >= 0) {               /* 列表满了，但这个网络保存过：挤掉最后一个没保存的 */
            for (int i = nap - 1; i >= 0; i--) if (ap[i].netid < 0) { slot = i; break; }
        }
        if (slot < 0) continue;
        snprintf(ap[slot].ssid, sizeof(ap[slot].ssid), "%s", ssid);
        ap[slot].auth = wf_get_int(r + 0x3c);
        ap[slot].level = wf_get_int(r + 0x40);
        ap[slot].netid = netid;
    }
    for (int k = 0; k < nnets; k++) {        /* 保存过但这次没有扫到的网络放在最后 */
        char ssid[WF_SSID];
        int found = 0;
        wf_get_str(ssid, sizeof(ssid), n + k * 112 + 4);
        for (int i = 0; i < nap; i++) if (!strcmp(ap[i].ssid, ssid)) { found = 1; break; }
        if (found || nap >= WF_MAX) continue;
        snprintf(ap[nap].ssid, sizeof(ap[nap].ssid), "%s", ssid);
        ap[nap].auth = wf_get_int(n + k * 112 + 0x68);
        ap[nap].level = 0;
        ap[nap].netid = wf_get_int(n + k * 112);
        nap++;
    }
    pthread_mutex_lock(&g_wf_mu);
    memcpy(g_wf_ap, ap, sizeof(ap));
    g_wf_nap = nap;
    g_wf_busy = 0;
    g_wf_gen++;
    pthread_mutex_unlock(&g_wf_mu);
}

/* 连接一个网络，并等出结果（仅后台线程） */
static void wf_do_connect(const wf_req_t *q)
{
    unsigned char b[0x70], req[92];
    int res = 2, seen7 = 0, done = 0;
    memset(req, 0, sizeof(req));
    if (q->netid >= 0) {
        wf_put_int(req + 0x54, q->netid);
    } else {
        snprintf((char *)req, 40, "%s", q->ssid);
        snprintf((char *)req + 0x28, 40, "%s", q->psk);
        wf_put_int(req + 0x50, q->auth);
        wf_put_int(req + 0x54, -1);
    }
    pthread_mutex_lock(&g_wf_mu);
    g_wf_busy = 2;
    snprintf(g_wf_target, sizeof(g_wf_target), "%s", q->ssid);
    g_wf_gen++;
    pthread_mutex_unlock(&g_wf_mu);
    if (wf_ok(svc_call(WF_SVC, WF_CMD_CONNECT, 1, req, sizeof(req), b, sizeof(b)), b)) {
        res = 0;
        for (int i = 0; i < WF_JOIN_SECS && !done; i++) {
            usleep(1000000);
            wf_do_status();
            pthread_mutex_lock(&g_wf_mu);
            int st = g_wf_st, ok = q->netid >= 0 ? g_wf_netid == q->netid : !strcmp(g_wf_ssid, q->ssid);
            pthread_mutex_unlock(&g_wf_mu);
            if (st == 5 && ok) { res = 1; done = 1; }          /* 连上并取得了地址 */
            else if (st == 6) { res = seen7 ? 3 : 2; done = 1; }   /* 连接失败 */
            else if (st == 7) seen7 = 1;                          /* 密码可能不对，wifiNetd 还会再试 */
        }
        if (!res) res = seen7 ? 3 : 2;
    }
    printf("wifi: connect %s -> %s\n", q->ssid, res == 1 ? "ok" : res == 3 ? "wrong password" : "failed");
    pthread_mutex_lock(&g_wf_mu);
    g_wf_res = res;
    g_wf_busy = 0;
    g_wf_gen++;
    pthread_mutex_unlock(&g_wf_mu);
}

/* 把一件事交给后台线程 */
static void wf_ask(int cmd, const wf_req_t *q)
{
    pthread_mutex_lock(&g_wf_mu);
    if (q) g_wf_req = *q;
    if (cmd == 2) g_wf_res = 0;
    g_wf_cmd = cmd;
    pthread_mutex_unlock(&g_wf_mu);
}

static void *wf_worker(void *arg)
{
    (void)arg;
    int tick = 0;
    if (getenv("XZ_WIFIDBG")) {      /* 调试：打印原厂服务回复的原始内容，用来核对数据的排列方式和扫描用的时间 */
        static unsigned char b[0x904], n[0x704];
        char s[WF_SSID], s2[20];
        int r;
        usleep(5000000);
        r = svc_call(WF_SVC, WF_CMD_INFO, 1, NULL, 0, b, sizeof(b));
        s[0] = s2[0] = '\0';
        if (r == 0x70) { wf_get_str(s, sizeof(s), b + 0x1c); wf_get_str(s2, sizeof(s2), b + 0x5c); }
        printf("[WIFIDBG] info ret=%d netid=%d status=%d ssid=%s ip=%s\n", r, r == 0x70 ? wf_get_int(b) : -1,
               r == 0x70 ? wf_get_int(b + 4) : -1, s, s2);
        r = svc_call(WF_SVC, WF_CMD_NETS, 1, NULL, 0, n, sizeof(n));
        int nn = r == 0x704 ? wf_get_int(n + 0x700) : -1;
        printf("[WIFIDBG] nets ret=%d count=%d\n", r, nn);
        for (int k = 0; k < nn && k < 16; k++) {
            wf_get_str(s, sizeof(s), n + k * 112 + 4);
            printf("[WIFIDBG] net %d: netid=%d ssid=%s key_mgmt=%d\n", k, wf_get_int(n + k * 112), s,
                   wf_get_int(n + k * 112 + 0x68));
        }
        r = svc_call(WF_SVC, WF_CMD_SCAN, 1, "0", 1, b, 1);
        printf("[WIFIDBG] scan ret=%d first=%d\n", r, r == 1 ? b[0] : -1);
        for (int i = 0; i < 16; i++) {
            usleep(500000);
            r = svc_call(WF_SVC, WF_CMD_RESULTS, 1, NULL, 0, b, sizeof(b));
            s[0] = '\0';
            if (r == 0x904) wf_get_str(s, sizeof(s), b);
            printf("[WIFIDBG] t=%.1fs results ret=%d count=%d first=%s level=%d ch=%d\n", (i + 1) * 0.5, r,
                   r == 0x904 ? wf_get_int(b + 0x900) : -1, s, r == 0x904 ? wf_get_int(b + 0x40) : 0,
                   r == 0x904 ? wf_get_int(b + 0x44) : 0);
        }
    }
    for (;;) {
        int cmd;
        wf_req_t q;
        pthread_mutex_lock(&g_wf_mu);
        cmd = g_wf_cmd;
        q = g_wf_req;
        g_wf_cmd = 0;
        pthread_mutex_unlock(&g_wf_mu);
        if (cmd == 1) {
            wf_do_scan();
        } else if (cmd == 2) {
            wf_do_connect(&q);
            wf_do_scan();                 /* 连接之后保存过的网络可能变了，重新取一次列表 */
        } else if (cmd == 3) {
            char s[12];
            unsigned char r[4];
            snprintf(s, sizeof(s), "%d", q.netid);
            printf("wifi: forget %d -> %d\n", q.netid,
                   wf_ok(svc_call(WF_SVC, WF_CMD_FORGET, 1, s, (int)strlen(s), r, sizeof(r)), r));
            wf_do_scan();
        } else {
            if (++tick >= (g_wf_fast ? 2 : 10)) { tick = 0; wf_do_status(); }   /* 平时每 5 秒查一次，开着列表时每 1 秒 */
            usleep(500000);
        }
    }
    return NULL;
}

/* ---------- 开关（大音量模式、呼吸灯共用） ----------
   界面库里的开关控件没有启用，这里用两个圆角矩形拼一个（52×30）：关着时轨道是灰色、圆点在左边；
   打开时轨道是绿色、圆点在右边。旁边另外用文字写明"已开启"或"已关闭"。 */
static lv_obj_t *g_set_loud_sw, *g_set_led_sw, *g_set_loud_st, *g_set_led_st;
static lv_obj_t *g_set_wifi_val;      /* 设置页上会变的文字：当前连接的网络 */

static lv_obj_t *sw_new(lv_obj_t *parent, int x, int y, int id)
{
    lv_obj_t *s = box_new(parent, x, y, 52, 30, C_BTN, LV_RADIUS_CIRCLE);
    lv_obj_add_flag(s, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s, panel_btn_cb, LV_EVENT_CLICKED, (void *)(intptr_t)id);
    /* 圆点不能接收点击：普通的容器默认就是可以点击的，如果不管它，点在圆点上时点击会被圆点收走，开关就没有反应 */
    lv_obj_clear_flag(box_new(s, 3, 3, 24, 24, C_TEXT, LV_RADIUS_CIRCLE), LV_OBJ_FLAG_CLICKABLE);
    return s;
}

static void sw_set(lv_obj_t *s, int on)
{
    if (!s) return;
    lv_obj_set_style_bg_color(s, C(on ? C_ON_BD : C_BTN), 0);
    lv_obj_t *k = lv_obj_get_child(s, 0);
    lv_obj_set_x(k, on ? 25 : 3);
    lv_obj_set_style_bg_color(k, C(on ? C_BLACK : C_TEXT), 0);
}

static void sw_status(lv_obj_t *l, int on)
{
    if (!l) return;
    label_set(l, on ? "已开启" : "已关闭");
    lv_obj_set_style_text_color(l, C(on ? C_ON_BD : C_DIM), 0);
}

/* ---------- 大音量模式、呼吸灯 ---------- */
/* 大音量模式：让 msg_server 打开(1)或关闭(0)硬件上的音量增强，命令码 0x458（原厂接口
   sound_set_volume_enhance 发的就是它）。打开时音量不再按原厂的换算表压低，音量的数值会跟着变化。
   msg_server 不保存这个状态，原厂的配置里也没有开机恢复它的地方，所以记在 xzui 自己的设置文件里，
   每次 xzui 启动时按文件恢复。 */
static void loud_set(int on)
{
    int v = on;
    if (getenv("XZ_CLICKDBG")) printf("loud_set(%d), was %d\n", on, g_loud);
    g_loud = on;
    if (svc_call("msg_server", 0x458, 0, &v, 4, NULL, 0) != 0) printf("loud mode: msg_server did not answer\n");
    int nv = vol_get();                   /* 换算方式变了，重新读一次音量 */
    if (nv >= 0) g_vol = nv;
    sw_set(g_set_loud_sw, on);
    sw_status(g_set_loud_st, on);
    prefs_save();
    settings_refresh();
}

/* 呼吸灯：由原厂服务 mqtt_custom_server 控制，命令码 0x2cec（原厂接口 led_shut_down 发的就是它）。
   原厂不保存这个开关，每次开机都是关的；这里同样记在 xzui 的设置文件里，启动时恢复。 */
static void led_set(int on)
{
    int v = on;
    g_led = on;
    if (svc_call("mqtt_custom_server", 0x2cec, 0, &v, 4, NULL, 0) != 0) printf("led: mqtt_custom_server did not answer\n");
    sw_set(g_set_led_sw, on);
    sw_status(g_set_led_st, on);
    prefs_save();
}

/* ---------- 确认框 ---------- */
static int g_cfm_kind, g_cfm_netid;   /* 1：恢复原厂界面；2：忘记一个保存过的网络（编号 g_cfm_netid） */

static void cfm_close(void)
{
    if (g_cfm) { lv_obj_del(g_cfm); g_cfm = NULL; }
}

/* 临时恢复原厂界面：创建停用标记后重启。下次开机时包装脚本看到这个标记，就不再用替身程序顶替原厂桌面。
   要回到 xzui 的界面，删除 /var/upgrade/DISABLE_STUB 后重启。 */
static void stock_ui_restore(void)
{
    FILE *f = fopen("/var/upgrade/DISABLE_STUB", "w");
    if (!f) { printf("stock ui: cannot create DISABLE_STUB errno=%d\n", errno); return; }
    fclose(f);
    sync();
    printf("stock ui: DISABLE_STUB created, rebooting\n");
    touch_grab(0);
    if (system("/sbin/reboot") != 0) { sync(); reboot(RB_AUTOBOOT); }
}

static void cfm_yes(void)
{
    int kind = g_cfm_kind, netid = g_cfm_netid;
    cfm_close();
    if (kind == 1) { stock_ui_restore(); return; }
    if (kind == 2 && netid >= 0) {
        wf_req_t q;
        memset(&q, 0, sizeof(q));
        q.netid = netid;
        wf_ask(3, &q);
    }
}

static void cfm_open(int kind, int arg)
{
    char body[160];
    int pw = 560, ph = kind == 1 ? 300 : 240, w = (pw - 24 * 2 - 16) / 2;
    g_cfm_netid = -1;
    body[0] = '\0';
    if (kind == 2) {
        wf_ap_t a;
        int ok;
        pthread_mutex_lock(&g_wf_mu);
        ok = arg >= 0 && arg < g_wf_nap && g_wf_busy != 2;
        a = g_wf_ap[ok ? arg : 0];
        pthread_mutex_unlock(&g_wf_mu);
        if (!ok || a.netid < 0) return;
        g_cfm_netid = a.netid;
        snprintf(body, sizeof(body), "不再保存网络 \"%s\"。\n忘记之后要重新输入密码才能连接。", a.ssid);
    } else {
        snprintf(body, sizeof(body), "下次开机时显示设备原来的界面，\n对话改用原厂的对话界面。\n要回到现在的界面：删除文件\n/var/upgrade/DISABLE_STUB 后重启。");
    }
    cfm_close();
    g_cfm_kind = kind;
    lv_obj_t *m = box_new(lv_layer_top(), 0, 0, SCR_W, SCR_H, 0, 0);   /* 遮罩：把后面的画面压暗 */
    lv_obj_set_style_bg_color(m, C(C_BLACK), 0);       /* box_new 把纯黑当作"没有背景"，所以这里要再写一次 */
    lv_obj_set_style_bg_opa(m, LV_OPA_70, 0);
    lv_obj_add_flag(m, LV_OBJ_FLAG_CLICKABLE);
    g_cfm = m;
    lv_obj_t *p = box_new(m, (SCR_W - pw) / 2, (SCR_H - ph) / 2, pw, ph, C_PANEL, 14);
    lv_obj_add_flag(p, LV_OBJ_FLAG_CLICKABLE);
    obj_set_glass(p);
    if (kind == 1) {                     /* 恢复原厂界面是不可逆的方向，边线用红色提醒 */
        lv_obj_set_style_border_color(p, C(C_WARN), 0);
        lv_obj_set_style_border_opa(p, LV_OPA_COVER, 0);
    }
    label_new(p, 24, 20, pw - 48, F26, C_TEXT, LV_TEXT_ALIGN_LEFT, kind == 1 ? "恢复原厂界面？" : "忘记这个网络？");
    label_new(p, 24, 70, pw - 48, F20, C_TEXT, LV_TEXT_ALIGN_LEFT, body);
    btn_new(p, 24, ph - 72, w, 52, "取消", F20, BTN_CONFIRM_NO);
    lv_obj_t *b = btn_new(p, pw - 24 - w, ph - 72, w, 52, kind == 1 ? "重启并恢复" : "忘记", F20, BTN_CONFIRM_YES);
    lv_obj_set_style_bg_color(b, C(C_WARN), 0);       /* 红色的按钮：点下去之后设备会重启，或者会删掉一个保存过的网络 */
    lv_obj_set_style_bg_color(b, C(0xB32B22), LV_STATE_PRESSED);
    lv_obj_set_style_border_width(b, 0, 0);
    lv_obj_set_style_text_color(lv_obj_get_child(b, 0), C(C_TEXT), 0);
}

/* ---------- 密码键盘 ---------- */
/* 界面库里的键盘控件没有启用，这里用按钮拼一个：4 行 10 列，共 40 个键。每张表是一排排键上的文字，
   每张表必须正好有 40 项（少一项时最后一项是空指针，画键盘时会出错）：
   第 29 个是"删除"，第 30、31 个用来切换符号和大写，第 39 个是"连接" */
static const char *const KB_LOWER[40] = {
    "1", "2", "3", "4", "5", "6", "7", "8", "9", "0",
    "q", "w", "e", "r", "t", "y", "u", "i", "o", "p",
    "a", "s", "d", "f", "g", "h", "j", "k", "l", "删除",
    "#+=", "Aa", "z", "x", "c", "v", "b", "n", "m", "连接" };
static const char *const KB_UPPER[40] = {
    "1", "2", "3", "4", "5", "6", "7", "8", "9", "0",
    "Q", "W", "E", "R", "T", "Y", "U", "I", "O", "P",
    "A", "S", "D", "F", "G", "H", "J", "K", "L", "删除",
    "#+=", "aA", "Z", "X", "C", "V", "B", "N", "M", "连接" };
static const char *const KB_SYM[40] = {
    "1", "2", "3", "4", "5", "6", "7", "8", "9", "0",
    "@", "#", "$", "_", "&", "-", "+", "(", ")", "/",
    "*", "\"", "'", ":", ";", "!", "?", ",", "^", "删除",
    "ABC", "Aa", ".", "\\", "<", ">", "=", "|", "~", "连接" };
static char g_kb_ssid[WF_SSID], g_kb_psw[64];
static int g_kb_auth, g_kb_shift, g_kb_sym;
static lv_obj_t *g_kb_key[40], *g_kb_psw_lbl, *g_kb_show_btn;

static void kb_close(void)
{
    if (!g_kb) return;
    memset(g_kb_psw, 0, sizeof(g_kb_psw));
    lv_obj_del(g_kb);
    g_kb = NULL;
}

static void kb_render(void)
{
    const char *const *tbl = g_kb_sym ? KB_SYM : g_kb_shift ? KB_UPPER : KB_LOWER;
    char s[72];
    int n = (int)strlen(g_kb_psw);
    if (!g_kb) return;
    for (int i = 0; i < 40; i++) {
        if (tbl[i]) label_set(lv_obj_get_child(g_kb_key[i], 0), tbl[i]);   /* 表里缺项时这一格留空 */
        else printf("keyboard: table item %d missing\n", i);
    }
    lv_obj_set_style_bg_color(g_kb_key[30], C(g_kb_sym ? C_BTN_PR : C_BTN), 0);
    lv_obj_set_style_bg_color(g_kb_key[31], C(!g_kb_sym && g_kb_shift ? C_BTN_PR : C_BTN), 0);
    lv_obj_set_style_bg_color(g_kb_key[39], C(n >= 8 ? C_ON_BD : C_BTN), 0);
    if (g_kb_show) snprintf(s, sizeof(s), "%s_", g_kb_psw);
    else {
        for (int i = 0; i < n; i++) s[i] = '*';
        s[n] = '_';
        s[n + 1] = '\0';
    }
    label_set(g_kb_psw_lbl, s);
    lv_obj_set_style_text_color(g_kb_psw_lbl, C(C_TEXT), 0);
    label_set(lv_obj_get_child(g_kb_show_btn, 0), g_kb_show ? "隐藏" : "显示");
}

static void kb_open(const char *ssid, int auth)
{
    if (!g_sheet) return;
    kb_close();
    snprintf(g_kb_ssid, sizeof(g_kb_ssid), "%s", ssid);
    g_kb_psw[0] = '\0';
    g_kb_auth = auth;
    g_kb_shift = g_kb_sym = 0;
    g_kb_show = 0;
    lv_obj_t *k = box_new(g_sheet, 0, 0, SCR_W, SCR_H, 0, 0);
    lv_obj_set_style_bg_color(k, C(C_BG), 0);
    lv_obj_set_style_bg_opa(k, LV_OPA_COVER, 0);
    lv_obj_add_flag(k, LV_OBJ_FLAG_CLICKABLE);
    g_kb = k;
    lv_obj_t *top = box_new(k, 0, 0, SCR_W, TOP_H, C_PANEL, 0);
    btn_new(top, 12, 10, 76, 36, "取消", F20, BTN_KB_CANCEL);
    lv_obj_t *l = label_new(top, 104, 13, 600, F26, C_TEXT, LV_TEXT_ALIGN_LEFT, ssid);
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    g_kb_show_btn = btn_new(top, SCR_W - 88, 10, 76, 36, "显示", F20, BTN_KB_SHOW);
    lv_obj_t *f = box_new(k, 16, 68, SCR_W - 32, 64, C_PANEL, 12);
    lv_obj_set_style_border_width(f, 1, 0);
    lv_obj_set_style_border_color(f, C(C_BORDER), 0);
    lv_obj_set_style_border_opa(f, LV_OPA_COVER, 0);
    label_new(f, 14, 6, 0, F16, C_DIM, LV_TEXT_ALIGN_LEFT, "密码");
    g_kb_psw_lbl = label_new(f, 64, 14, SCR_W - 32 - 78, F26, C_TEXT, LV_TEXT_ALIGN_LEFT, "");
    for (int i = 0; i < 40; i++)
        g_kb_key[i] = btn_new(k, 13 + (i % 10) * 78, 150 + (i / 10) * 68, 72, 60, "", F22, BTN_KB_BASE + i);
    label_new(k, 0, 428, SCR_W, F20, C_DIM, LV_TEXT_ALIGN_CENTER, "密码是 8 到 63 位。写好后点\"连接\"");
    kb_render();
}

static void kb_key(int i)
{
    const char *const *tbl = g_kb_sym ? KB_SYM : g_kb_shift ? KB_UPPER : KB_LOWER;
    int n = (int)strlen(g_kb_psw);
    if (i < 0 || i >= 40) return;
    if (i == 29) {
        if (n > 0) g_kb_psw[n - 1] = '\0';
    } else if (i == 30) {
        g_kb_sym = !g_kb_sym;
    } else if (i == 31) {
        if (g_kb_sym) g_kb_shift = 1;
        else g_kb_shift = !g_kb_shift;
        g_kb_sym = 0;
    } else if (i == 39) {
        wf_req_t q;
        if (n < 8) {                     /* 密码太短：把输入的文字变成红色，提醒还不够长 */
            lv_obj_set_style_text_color(g_kb_psw_lbl, C(C_WARN), 0);
            return;
        }
        memset(&q, 0, sizeof(q));
        q.netid = -1;
        snprintf(q.ssid, sizeof(q.ssid), "%s", g_kb_ssid);
        snprintf(q.psk, sizeof(q.psk), "%s", g_kb_psw);
        q.auth = g_kb_auth;
        kb_close();
        wf_ask(2, &q);
        return;
    } else if (n < 63 && tbl[i]) {
        g_kb_psw[n] = tbl[i][0];
        g_kb_psw[n + 1] = '\0';
    }
    kb_render();
}

/* ---------- 二级界面：Wi-Fi 列表、关于本机 ---------- */
static int g_sheet_kind;                 /* 1：Wi-Fi 列表，2：关于本机 */
static lv_obj_t *g_wf_list, *g_wf_cur, *g_wf_hint;
static int g_wf_list_gen = -1;           /* 网络列表是用第几版数据画的 */
static char g_wf_note[80];               /* 显示 3 秒的提示，例如"这个网络需要企业级认证" */
static uint32_t g_wf_note_ms;

static void sheet_close(void)
{
    if (g_cfm) cfm_close();
    if (g_kb) kb_close();
    if (g_sheet) { lv_obj_del(g_sheet); g_sheet = NULL; }
    g_wf_list = g_wf_cur = g_wf_hint = NULL;
    g_wf_list_gen = -1;
    g_wf_note[0] = '\0';
    pthread_mutex_lock(&g_wf_mu);
    g_wf_fast = 0;
    pthread_mutex_unlock(&g_wf_mu);
}

/* 盖住整个屏幕，顶上一条是"返回"和标题。返回顶栏，方便调用者再往上放按钮 */
static lv_obj_t *sheet_open(int kind, const char *title)
{
    sheet_close();
    lv_obj_t *s = box_new(lv_layer_top(), 0, 0, SCR_W, SCR_H, 0, 0);   /* 纯黑的底，盖住下面的页面 */
    lv_obj_set_style_bg_color(s, C(C_BG), 0);
    lv_obj_set_style_bg_opa(s, LV_OPA_COVER, 0);
    lv_obj_add_flag(s, LV_OBJ_FLAG_CLICKABLE);
    g_sheet = s;
    g_sheet_kind = kind;
    lv_obj_t *top = box_new(s, 0, 0, SCR_W, TOP_H, C_PANEL, 0);
    btn_new(top, 12, 10, 76, 36, "返回", F20, BTN_SHEET_BACK);
    label_new(top, 104, 13, 600, F26, C_TEXT, LV_TEXT_ALIGN_LEFT, title);
    return top;
}

static void wf_scan_start(void)
{
    pthread_mutex_lock(&g_wf_mu);
    if (g_wf_busy != 2) g_wf_cmd = 1;
    pthread_mutex_unlock(&g_wf_mu);
}

static void wf_sheet_open(void)
{
    btn_new(sheet_open(1, "Wi-Fi"), SCR_W - 88, 10, 76, 36, "刷新", F20, BTN_WF_REFRESH);
    g_wf_cur = label_new(g_sheet, 16, 64, SCR_W - 32, F20, C_DIM, LV_TEXT_ALIGN_LEFT, "");
    g_wf_hint = label_new(g_sheet, 16, 94, SCR_W - 32, F20, C_ACCENT, LV_TEXT_ALIGN_LEFT, "");
    lv_obj_t *list = box_new(g_sheet, 0, 128, SCR_W, SCR_H - 128, 0, 0);
    lv_obj_add_flag(list, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);   /* 网络多的时候可以上下滑动 */
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_set_style_pad_bottom(list, 8, 0);
    g_wf_list = list;
    g_wf_list_gen = -1;
    g_wf_note[0] = '\0';
    pthread_mutex_lock(&g_wf_mu);
    g_wf_fast = 1;
    if (g_wf_busy != 2) g_wf_res = 0;
    g_wf_cmd = 1;
    pthread_mutex_unlock(&g_wf_mu);
}

static void wf_row_click(int i)
{
    wf_ap_t a;
    wf_req_t q;
    int ok;
    pthread_mutex_lock(&g_wf_mu);
    ok = i >= 0 && i < g_wf_nap && g_wf_busy != 2;
    a = g_wf_ap[ok ? i : 0];
    pthread_mutex_unlock(&g_wf_mu);
    if (!ok) return;
    if (a.auth == 3) {
        snprintf(g_wf_note, sizeof(g_wf_note), "这个网络需要企业级认证，设备不支持");
        g_wf_note_ms = now_ms();
        return;
    }
    memset(&q, 0, sizeof(q));
    snprintf(q.ssid, sizeof(q.ssid), "%s", a.ssid);
    q.netid = -1;
    if (a.netid >= 0 || a.auth == 0) {    /* 保存过的网络用保存的密码；开放网络不需要密码 */
        q.netid = a.netid;
        q.auth = a.auth;
        wf_ask(2, &q);
    } else {
        kb_open(a.ssid, a.auth);          /* 其余的网络要输入密码 */
    }
}

/* Wi-Fi 列表：按后台线程准备好的数据重画网络列表 */
static void wf_list_draw(const wf_ap_t *ap, int nap, const char *cur, int st)
{
    static const char *const AUTH_NAME[4] = { "开放网络", "WEP", "需要密码", "企业级" };
    char t[32];
    lv_obj_clean(g_wf_list);
    for (int i = 0; i < nap; i++) {
        int conn = st == 5 && cur[0] && !strcmp(ap[i].ssid, cur);
        int bars = ap[i].level >= -60 ? 3 : ap[i].level >= -75 ? 2 : ap[i].level ? 1 : 0;
        lv_obj_t *r = box_new(g_wf_list, 16, 8 + i * 62, SCR_W - 32, 56, C_PANEL, 12);
        lv_obj_set_style_border_width(r, conn ? 2 : 1, 0);
        lv_obj_set_style_border_color(r, C(conn ? C_ON_BD : C_BORDER), 0);
        lv_obj_set_style_border_opa(r, LV_OPA_COVER, 0);
        lv_obj_add_flag(r, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(r, panel_btn_cb, LV_EVENT_CLICKED, (void *)(intptr_t)(BTN_WF_ROW + i));
        lv_obj_t *l = label_new(r, 16, 15, 380, F22, conn ? C_ON_BD : C_TEXT, LV_TEXT_ALIGN_LEFT, ap[i].ssid);
        lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
        for (int k = 0; k < 3; k++)       /* 信号强度：三根竖条，信号越强点亮的越多 */
            lv_obj_clear_flag(box_new(r, 408 + k * 11, 41 - (8 + k * 6), 7, 8 + k * 6, k < bars ? C_TEXT : C_BORDER, 2),
                              LV_OBJ_FLAG_CLICKABLE);   /* 竖条不接收点击，点在它上面也算点了这一行 */
        if (conn) snprintf(t, sizeof(t), "%s", "已连接");
        else if (ap[i].netid >= 0) snprintf(t, sizeof(t), "%s", ap[i].level ? "已保存" : "已保存，不在附近");
        else snprintf(t, sizeof(t), "%s", AUTH_NAME[ap[i].auth >= 0 && ap[i].auth <= 3 ? ap[i].auth : 3]);
        label_new(r, 448, 18, 170, F16, conn ? C_ON_BD : C_DIM, LV_TEXT_ALIGN_LEFT, t);
        if (ap[i].netid >= 0) btn_new(r, SCR_W - 32 - 16 - 72, 10, 72, 36, "忘记", F16, BTN_WF_FORGET + i);
    }
    if (!nap) label_new(g_wf_list, 0, 32, SCR_W, F20, C_DIM, LV_TEXT_ALIGN_CENTER, "没有找到网络");
}

static int about_row(lv_obj_t *s, int y, const char *name, const char *value)
{
    lv_obj_t *c = box_new(s, 16, y, SCR_W - 32, 46, C_PANEL, 12);
    lv_obj_set_style_border_width(c, 1, 0);
    lv_obj_set_style_border_color(c, C(C_BORDER), 0);
    lv_obj_set_style_border_opa(c, LV_OPA_COVER, 0);
    label_new(c, 16, 11, 240, F20, C_DIM, LV_TEXT_ALIGN_LEFT, name);
    lv_obj_t *l = label_new(c, 264, 11, SCR_W - 32 - 264 - 16, F20, C_TEXT, LV_TEXT_ALIGN_LEFT, value);
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    return y + 50;
}

static void about_sheet_open(void)
{
    char v[96], ip[24] = "", mac[24] = "", ver[24] = "";
    struct ifreq ifr;
    struct statfs fs;
    FILE *f;
    sheet_open(2, "关于本机");
    int fd = socket(AF_INET, SOCK_DGRAM, 0);        /* 网络地址：问系统网卡 wlan0 的地址 */
    if (fd >= 0) {
        memset(&ifr, 0, sizeof(ifr));
        snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "wlan0");
        if (ioctl(fd, SIOCGIFADDR, &ifr) == 0) {
            struct sockaddr_in *sa = (struct sockaddr_in *)&ifr.ifr_addr;
            if (sa->sin_addr.s_addr != 0) snprintf(ip, sizeof(ip), "%s", inet_ntoa(sa->sin_addr));
        }
        close(fd);
    }
    f = fopen("/sys/class/net/wlan0/address", "r");
    if (f) { if (fscanf(f, "%23s", mac) != 1) mac[0] = '\0'; fclose(f); }
    f = fopen("/var/upgrade/.xiaozhi_version", "r");
    if (f) { if (fscanf(f, "%23s", ver) != 1) ver[0] = '\0'; fclose(f); }
    read_sysinfo();
    int y = TOP_H + 10;                 /* 从顶栏下面开始，八行正好放到屏幕底部 */
    y = about_row(g_sheet, y, "设备型号", "智伴 1X（GS705B）");
    y = about_row(g_sheet, y, "网络地址", ip[0] ? ip : "没有连接网络");
    y = about_row(g_sheet, y, "MAC 地址", mac[0] ? mac : "未知");
    if (g_batt < 0) snprintf(v, sizeof(v), "未知");
    else snprintf(v, sizeof(v), "%d%%，%s", g_batt, g_batt_chg ? "正在充电" : "使用电池");
    y = about_row(g_sheet, y, "电量", v);
    if (statfs("/var/upgrade", &fs) == 0) {      /* 内部存储：xzui 所在的分区 */
        unsigned long long total = (unsigned long long)fs.f_blocks * fs.f_bsize;
        unsigned long long used = (unsigned long long)(fs.f_blocks - fs.f_bfree) * fs.f_bsize;
        snprintf(v, sizeof(v), "已用 %llu.%llu MB，共 %llu.%llu MB", used >> 20, used % 1048576 / 104858,
                 total >> 20, total % 1048576 / 104858);
    } else v[0] = '\0';
    y = about_row(g_sheet, y, "内部存储", v[0] ? v : "未知");
    y = about_row(g_sheet, y, "小智版本", ver[0] ? ver : "未知");
    snprintf(v, sizeof(v), "xzui，%s 编译", __DATE__);
    y = about_row(g_sheet, y, "界面程序", v);
    y = about_row(g_sheet, y, "桌面", g_stub ? "xzui 顶替了原厂桌面" : "与原厂桌面同时运行");
}

/* 每 300 毫秒一次：把后台线程拿到的 Wi-Fi 数据和当前音量显示到界面上（文字没有变化时不会重画） */
static void settings_refresh(void)
{
    static wf_ap_t ap[WF_MAX];
    char cur[WF_SSID], ip[20], target[WF_SSID], h[96];
    int nap = 0, busy = 0, res = 0, gen = 0, st = 0;
    pthread_mutex_lock(&g_wf_mu);
    if (g_sheet && g_sheet_kind == 1) {
        nap = g_wf_nap;
        memcpy(ap, g_wf_ap, sizeof(ap));
    }
    snprintf(cur, sizeof(cur), "%s", g_wf_ssid);
    snprintf(ip, sizeof(ip), "%s", g_wf_ip);
    snprintf(target, sizeof(target), "%s", g_wf_target);
    busy = g_wf_busy;
    res = g_wf_res;
    gen = g_wf_gen;
    st = g_wf_st;
    pthread_mutex_unlock(&g_wf_mu);
    if (g_set_wifi_val) {                /* 设置页上的 Wi-Fi 一行：显示当前连接的网络 */
        int conn = st == 5 && cur[0];
        label_set(g_set_wifi_val, conn ? cur : "未连接");
        lv_obj_set_style_text_color(g_set_wifi_val, C(conn ? C_ON_BD : C_DIM), 0);
    }
    if (!g_sheet || g_sheet_kind != 1) return;
    int col = C_DIM;
    h[0] = '\0';
    if (g_wf_note[0]) {
        if ((uint32_t)(now_ms() - g_wf_note_ms) < 3000) { snprintf(h, sizeof(h), "%s", g_wf_note); col = C_WARN; }
        else g_wf_note[0] = '\0';
    }
    if (!h[0]) {
        if (busy == 1) { snprintf(h, sizeof(h), "正在扫描附近的网络..."); col = C_ACCENT; }
        else if (busy == 2) { snprintf(h, sizeof(h), "正在连接到 %s ...", target); col = C_ACCENT; }
        else if (res == 1) { snprintf(h, sizeof(h), "已连接到 %s", target); col = C_ON_BD; }
        else if (res == 2) { snprintf(h, sizeof(h), "连接失败，请再试一次"); col = C_WARN; }
        else if (res == 3) { snprintf(h, sizeof(h), "连接失败，密码可能不对"); col = C_WARN; }
        else snprintf(h, sizeof(h), "点一个网络就能连接。需要密码的网络会弹出键盘");
    }
    label_set(g_wf_hint, h);
    lv_obj_set_style_text_color(g_wf_hint, C(col), 0);
    if (st == 5 && cur[0]) snprintf(h, sizeof(h), "当前连接：%s    %s", cur, ip);
    else snprintf(h, sizeof(h), "当前连接：没有连接");
    label_set(g_wf_cur, h);
    if (gen != g_wf_list_gen) {
        g_wf_list_gen = gen;
        wf_list_draw(ap, nap, cur, st);
    }
}

static void timer_settings(lv_timer_t *t)
{
    LV_UNUSED(t);
    settings_refresh();
}

static void dbg_cfm_timer(lv_timer_t *t);

/* 调试：环境变量 XZ_SHEET。设备上没法代点屏幕，用它直接打开设置页的各个二级界面：
   wifi（网络列表）、about（关于本机）、kb（密码键盘）、cfm（确认框）、stock（恢复原厂界面的确认框）；
   另有 loud（切换一次大音量模式）、led（切换一次呼吸灯）、vol（音量加一档） */
static void dbg_sheet_timer(lv_timer_t *t)
{
    const char *s = getenv("XZ_SHEET");
    lv_timer_del(t);
    if (!strcmp(s, "wifi")) wf_sheet_open();
    else if (!strcmp(s, "about")) about_sheet_open();
    else if (!strcmp(s, "kb")) { wf_sheet_open(); kb_open("Test-Network", 2); }
    else if (!strcmp(s, "cfm")) { wf_sheet_open(); lv_timer_create(dbg_cfm_timer, 8000, NULL); }
    else if (!strcmp(s, "stock")) { wf_sheet_open(); cfm_open(1, -1); }
    else if (!strcmp(s, "loud")) loud_set(!g_loud);
    else if (!strcmp(s, "led")) led_set(!g_led);
    else if (!strcmp(s, "vol")) vol_set(g_vol + VOL_STEP);
}

static void dbg_cfm_timer(lv_timer_t *t)
{
    lv_timer_del(t);
    cfm_open(2, 0);          /* 列表里第一个网络是当前连接的网络，它保存过，所以会出现"忘记"的确认框 */
}

/* ---------- 板块：设置 ----------
   左边一列四项：Wi-Fi、息屏时间、屏幕亮度、立即息屏；右边一列四项：大音量模式、呼吸灯、关于本机、
   临时恢复原厂界面。这里的每一项都只在用户点了之后才起作用；不进这一页、不点这些按钮时，
   设备的行为和没有这一页时完全一样。 */
static const int SCR_SECS[4] = { 0, 30, 60, 300 };      /* 息屏时间的四个选项（秒），0 表示常亮 */
static const int BRIGHT_VALS[4] = { 800, 600, 400, 200 };   /* 屏幕亮度的四个档位，范围是 0 到 900；400 是系统默认的亮度 */
static lv_obj_t *g_set_scr_btn[4];
static lv_obj_t *g_set_bri_btn[4];

/* 设置息屏时间并保存 */
static void scr_sec_set(int i)
{
    if (i < 0 || i > 3) return;
    g_scr_sec = SCR_SECS[i];
    for (int k = 0; k < 4; k++)
        if (g_set_scr_btn[k]) lv_obj_set_style_bg_color(g_set_scr_btn[k], C(k == i ? C_BTN_PR : C_BTN), 0);
    prefs_save();
}

/* 设置屏幕亮度并保存 */
static void bright_set(int i)
{
    if (i < 0 || i > 3) return;
    g_bright = BRIGHT_VALS[i];
    bright_apply();
    for (int k = 0; k < 4; k++)
        if (g_set_bri_btn[k]) lv_obj_set_style_bg_color(g_set_bri_btn[k], C(k == i ? C_BTN_PR : C_BTN), 0);
    prefs_save();
}

static lv_obj_t *g_set_scr_btn[4];
static lv_obj_t *g_set_bri_btn[4];

/* 设置页的一行：圆角的深色面板，名称在左边（title 为空时只画出面板） */
static lv_obj_t *set_row(lv_obj_t *tile, int x, int y, int w, int h, const char *title)
{
    lv_obj_t *c = box_new(tile, x, y, w, h, C_PANEL, 14);
    lv_obj_set_style_border_width(c, 1, 0);
    lv_obj_set_style_border_color(c, C(C_BORDER), 0);
    lv_obj_set_style_border_opa(c, LV_OPA_COVER, 0);
    if (title[0]) label_new(c, 16, (h - 30) / 2, 0, F22, C_TEXT, LV_TEXT_ALIGN_LEFT, title);
    return c;
}

/* 一行里的四个选项按钮（息屏时间和屏幕亮度共用）：当前选中的那一个用蓝色突出 */
static void set_seg(lv_obj_t *c, int x, int y, const char *const names[4], const int values[4], int cur,
                    int id_base, lv_obj_t **btns)
{
    for (int i = 0; i < 4; i++) {
        btns[i] = btn_new(c, x + i * 78, y, 72, 44, names[i], F20, id_base + i);
        lv_obj_set_style_bg_color(btns[i], C(values[i] == cur ? C_BTN_PR : C_BTN), 0);
    }
}

static void build_set_tile(lv_obj_t *tile)
{
    const int W1 = 470, W2 = 274;                  /* 左边一列、右边一列的宽度 */
    const int x1 = 20, x2 = SCR_W - 20 - W2;
    const int H1 = 97, H2 = 98;                    /* 左边、右边每一行的高度 */
    static const char *const SCR_NAME[4] = { "常亮", "30 秒", "1 分钟", "5 分钟" };
    static const char *const BRI_NAME[4] = { "最亮", "亮", "标准", "较暗" };

    /* Wi-Fi：右边显示当前连接的网络。点这一行打开网络列表 */
    lv_obj_t *c = set_row(tile, x1, 2, W1, H1, "Wi-Fi");
    lv_obj_add_flag(c, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(c, panel_btn_cb, LV_EVENT_CLICKED, (void *)(intptr_t)BTN_WF_OPEN);
    g_set_wifi_val = label_new(c, 150, (H1 - 24) / 2, W1 - 150 - 40, F20, C_DIM, LV_TEXT_ALIGN_RIGHT, "");
    lv_label_set_long_mode(g_set_wifi_val, LV_LABEL_LONG_DOT);
    label_new(c, W1 - 34, (H1 - 26) / 2, 0, F22, C_DIM, LV_TEXT_ALIGN_LEFT, ">");


    /* 息屏时间 */
    c = set_row(tile, x1, 2 + H1 + 10, W1, H1, "息屏时间");
    set_seg(c, 148, (H1 - 44) / 2, SCR_NAME, SCR_SECS, g_scr_sec, BTN_SCR_BASE, g_set_scr_btn);

    /* 屏幕亮度。没有选过时把"标准"显示为当前档位，这时不去改动系统的亮度 */
    c = set_row(tile, x1, 2 + (H1 + 10) * 2, W1, H1, "屏幕亮度");
    set_seg(c, 148, (H1 - 44) / 2, BRI_NAME, BRIGHT_VALS, g_bright ? g_bright : 400, BTN_BRI_BASE, g_set_bri_btn);

    /* 立即息屏 */
    btn_new(tile, x1, 2 + (H1 + 10) * 3, W1, H1, "立即息屏", F22, BTN_SCR_OFF_NOW);

    /* 右边一列：大音量模式、呼吸灯 */
    c = set_row(tile, x2, 1, W2, H2, "");
    label_new(c, 16, 16, 0, F22, C_TEXT, LV_TEXT_ALIGN_LEFT, "大音量模式");
    g_set_loud_st = label_new(c, 16, 54, 160, F16, C_DIM, LV_TEXT_ALIGN_LEFT, "");
    g_set_loud_sw = sw_new(c, W2 - 68, 34, BTN_LOUD);
    sw_set(g_set_loud_sw, g_loud);
    sw_status(g_set_loud_st, g_loud);

    c = set_row(tile, x2, 1 + H2 + 10, W2, H2, "");
    label_new(c, 16, 16, 0, F22, C_TEXT, LV_TEXT_ALIGN_LEFT, "呼吸灯");
    g_set_led_st = label_new(c, 16, 54, 160, F16, C_DIM, LV_TEXT_ALIGN_LEFT, "");
    g_set_led_sw = sw_new(c, W2 - 68, 34, BTN_LED);
    sw_set(g_set_led_sw, g_led);
    sw_status(g_set_led_st, g_led);

    /* 关于本机 */
    c = set_row(tile, x2, 1 + (H2 + 10) * 2, W2, H2, "");
    lv_obj_add_flag(c, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(c, panel_btn_cb, LV_EVENT_CLICKED, (void *)(intptr_t)BTN_ABOUT);
    label_new(c, 16, 16, 0, F22, C_TEXT, LV_TEXT_ALIGN_LEFT, "关于本机");
    label_new(c, 16, 54, 200, F16, C_DIM, LV_TEXT_ALIGN_LEFT, "型号、地址、版本");
    label_new(c, W2 - 34, 36, 0, F22, C_DIM, LV_TEXT_ALIGN_LEFT, ">");

    /* 临时恢复原厂界面：只在 xzui 顶替了原厂桌面时才有 */
    if (g_stub) {
        c = set_row(tile, x2, 1 + (H2 + 10) * 3, W2, H2, "");
        lv_obj_t *b = btn_new(c, 16, 27, W2 - 32, 44, "临时恢复原厂界面", F20, BTN_STOCK_UI);
        lv_obj_set_style_border_width(b, 1, 0);
        lv_obj_set_style_border_color(b, C(C_WARN), 0);
        lv_obj_set_style_border_opa(b, LV_OPA_COVER, 0);
        lv_obj_set_style_text_color(lv_obj_get_child(b, 0), C(C_WARN), 0);
    }
    int v = vol_get();                 /* 设置页上要显示当前的音量 */
    if (v >= 0) g_vol = v;
}

/* 调试：XZ_STOCK=1 启动 3 秒后打开原厂设置；XZ_SCRNOW=1 启动 1 秒后息屏（配合 XZ_KEY 验证按键能点亮屏幕） */
static void dbg_stock_timer(lv_timer_t *t)
{
    lv_timer_del(t);
    stock_setting_open();
}

static void dbg_scr_timer(lv_timer_t *t)
{
    lv_timer_del(t);
    screen_backlight(0);
}

/* ---------------- 飞牛信息：两屏（0=总览 4 张大卡，1=资源监控风格的详情） ---------------- */
static volatile int g_fn_stop;

/* 走势图的数据：每次取数记一个点，只保留最近 FN_HIST 个。这些数组由 g_fn_mu 保护。 */
#define FN_HIST 90
typedef struct { float v[FN_HIST]; int n; } fn_hist_t;
static fn_hist_t g_fh_cpu, g_fh_mem, g_fh_rx, g_fh_tx, g_fh_rd, g_fh_wr;

static void hist_push(fn_hist_t *h, float v)
{
    if (h->n < FN_HIST) h->v[h->n++] = v;
    else {
        memmove(h->v, h->v + 1, (FN_HIST - 1) * sizeof(float));
        h->v[FN_HIST - 1] = v;
    }
}

static void fn_fetch(void)   /* 仅后台线程：解析并写 g_fn（持锁） */
{
    static char resp[4096];
    int n = xz_fn_fetch(resp, sizeof(resp));
    fn_info_t t;
    memset(&t, 0, sizeof(t));
    if (n > 0) {
        char v[128];
        if (json_find_str(resp, "\"host\"", v, sizeof(v)))       snprintf(t.host, sizeof(t.host), "%s", v);
        if (json_find_str(resp, "\"uptime_str\"", v, sizeof(v))) snprintf(t.up, sizeof(t.up), "%s", v);
        if (json_find_str(resp, "\"cpu_pct\"", v, sizeof(v)))    snprintf(t.cpu, sizeof(t.cpu), "%s", v);
        if (json_find_str(resp, "\"cpu_temp\"", v, sizeof(v)))   snprintf(t.cpu_temp, sizeof(t.cpu_temp), "%s", v);
        if (json_find_str(resp, "\"mem_pct\"", v, sizeof(v)))    snprintf(t.mem_pct, sizeof(t.mem_pct), "%s", v);
        if (json_find_str(resp, "\"mem_used_gb\"", v, sizeof(v))) snprintf(t.mem_used, sizeof(t.mem_used), "%s", v);
        if (json_find_str(resp, "\"mem_total_gb\"", v, sizeof(v))) snprintf(t.mem_total, sizeof(t.mem_total), "%s", v);
        if (json_find_str(resp, "\"net_rx_kbps\"", v, sizeof(v))) snprintf(t.net_rx, sizeof(t.net_rx), "%s", v);
        if (json_find_str(resp, "\"net_tx_kbps\"", v, sizeof(v))) snprintf(t.net_tx, sizeof(t.net_tx), "%s", v);
        if (json_find_str(resp, "\"cores\"", v, sizeof(v)))      snprintf(t.cores, sizeof(t.cores), "%s", v);
        if (json_find_str(resp, "\"load1\"", v, sizeof(v)))      snprintf(t.load1, sizeof(t.load1), "%s", v);
        if (json_find_str(resp, "\"load5\"", v, sizeof(v)))      snprintf(t.load5, sizeof(t.load5), "%s", v);
        if (json_find_str(resp, "\"load15\"", v, sizeof(v)))     snprintf(t.load15, sizeof(t.load15), "%s", v);
        if (json_find_str(resp, "\"mem_avail_gb\"", v, sizeof(v))) snprintf(t.mem_avail, sizeof(t.mem_avail), "%s", v);
        if (json_find_str(resp, "\"mem_cached_gb\"", v, sizeof(v))) snprintf(t.mem_cached, sizeof(t.mem_cached), "%s", v);
        if (json_find_str(resp, "\"swap_used_gb\"", v, sizeof(v))) snprintf(t.swap_used, sizeof(t.swap_used), "%s", v);
        if (json_find_str(resp, "\"swap_total_gb\"", v, sizeof(v))) snprintf(t.swap_total, sizeof(t.swap_total), "%s", v);
        if (json_find_str(resp, "\"net_rx_total_gb\"", v, sizeof(v))) snprintf(t.rx_total, sizeof(t.rx_total), "%s", v);
        if (json_find_str(resp, "\"net_tx_total_gb\"", v, sizeof(v))) snprintf(t.tx_total, sizeof(t.tx_total), "%s", v);
        if (json_find_str(resp, "\"disk_rd_kbps\"", v, sizeof(v))) snprintf(t.disk_rd, sizeof(t.disk_rd), "%s", v);
        if (json_find_str(resp, "\"disk_wr_kbps\"", v, sizeof(v))) snprintf(t.disk_wr, sizeof(t.disk_wr), "%s", v);
        t.online = 1;
        const char *p = resp;
        while (t.ndisk < 4 && (p = strstr(p, "\"mount\""))) {
            char mnt[12], tot[16], us[16], pc[12], tp[16];
            mnt[0]=tot[0]=us[0]=pc[0]=tp[0]=0;
            json_find_str(p, "\"mount\"", mnt, sizeof(mnt));
            json_find_str(p, "\"total_gb\"", tot, sizeof(tot));
            json_find_str(p, "\"used_gb\"", us, sizeof(us));
            json_find_str(p, "\"pct\"", pc, sizeof(pc));
            json_find_str(p, "\"temp\"", tp, sizeof(tp));
            snprintf(t.disks[t.ndisk].mount, sizeof(t.disks[t.ndisk].mount), "%s", mnt);
            snprintf(t.disks[t.ndisk].total, sizeof(t.disks[t.ndisk].total), "%s", tot);
            snprintf(t.disks[t.ndisk].used, sizeof(t.disks[t.ndisk].used), "%s", us);
            snprintf(t.disks[t.ndisk].pct, sizeof(t.disks[t.ndisk].pct), "%s", pc);
            snprintf(t.disks[t.ndisk].temp, sizeof(t.disks[t.ndisk].temp), "%s", tp);
            t.ndisk++;
            p += 7;
        }
    }
    pthread_mutex_lock(&g_fn_mu);
    g_fn = t;
    if (t.online) {            /* 给走势图记一个采样点 */
        hist_push(&g_fh_cpu, (float)atof(t.cpu));
        hist_push(&g_fh_mem, (float)atof(t.mem_pct));
        hist_push(&g_fh_rx, (float)atof(t.net_rx));
        hist_push(&g_fh_tx, (float)atof(t.net_tx));
        hist_push(&g_fh_rd, (float)atof(t.disk_rd));
        hist_push(&g_fh_wr, (float)atof(t.disk_wr));
    }
    pthread_mutex_unlock(&g_fn_mu);
}

static void *fn_worker(void *arg)
{
    (void)arg;
    while (!g_fn_stop) {
        fn_fetch();
        for (int i = 0; i < 10 && !g_fn_stop; i++) usleep(100000);   /* 每秒取一次，走势图才是每秒一个点 */
    }
    return NULL;
}

/* 小环形进度：arc 满圈=100%，value=百分比 */
static lv_obj_t *fn_arc(lv_obj_t *parent, int x, int y, int size, lv_obj_t **lbl_out, const char *txt)
{
    lv_obj_t *arc = lv_arc_create(parent);
    lv_obj_remove_style_all(arc);
    lv_obj_set_pos(arc, x, y);
    lv_obj_set_size(arc, size, size);
    lv_arc_set_rotation(arc, 0);
    lv_arc_set_bg_angles(arc, 0, 360);
    lv_arc_set_value(arc, 0);
    lv_obj_set_style_arc_width(arc, 7, LV_PART_MAIN);
    lv_obj_set_style_arc_color(arc, C(C_BTN), LV_PART_MAIN);
    lv_obj_set_style_arc_width(arc, 7, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(arc, C(C_ACCENT), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(arc, LV_OPA_TRANSP, LV_PART_KNOB);
    lv_obj_set_style_pad_all(arc, 0, LV_PART_KNOB);
    lv_obj_clear_flag(arc, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *l = label_new(arc, 0, size / 2 - 12, size, F20, C_TEXT, LV_TEXT_ALIGN_CENTER, txt);
    lv_obj_set_pos(l, 0, size / 2 - 12);
    if (lbl_out) *lbl_out = l;
    return arc;
}

/* fnOS 风格小卡（电脑页复用）：标题 + 内容区 */
static lv_obj_t *fn_card(lv_obj_t *parent, int x, int y, int w, int h, const char *title)
{
    lv_obj_t *card = box_new(parent, x, y, w, h, C_PANEL, 14);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_border_color(card, C(C_BORDER), 0);
    lv_obj_set_style_border_opa(card, LV_OPA_COVER, 0);
    label_new(card, 16, 10, w - 32, F20, C_TEXT, LV_TEXT_ALIGN_LEFT, title);
    return card;
}

/* 总览大卡外壳：标题 + 可点击。四张卡的详情都在同一个资源详情页里，
   所以卡片上不再各放一个"详情"按钮，入口只在总览的右上角放一个 */
static lv_obj_t *fn_bigcard(lv_obj_t *parent, int x, int y, int w, int h, const char *title, int idx)
{
    lv_obj_t *c = box_new(parent, x, y, w, h, C_PANEL, 14);
    lv_obj_set_style_border_width(c, 1, 0);
    lv_obj_set_style_border_color(c, C(C_BORDER), 0);
    lv_obj_set_style_border_opa(c, LV_OPA_COVER, 0);
    label_new(c, 16, 14, w - 32, F22, C_TEXT, LV_TEXT_ALIGN_LEFT, title);
    lv_obj_add_flag(c, LV_OBJ_FLAG_CLICKABLE);      /* 点卡片也能进入资源详情，停在这张卡对应的那一页 */
    lv_obj_add_event_cb(c, panel_btn_cb, LV_EVENT_CLICKED, (void *)(intptr_t)(BTN_FN_CARD + idx));
    return c;
}

static lv_obj_t *g_fn_ov;             /* 总览容器 */
static void build_fn_detail(lv_obj_t *tile);   /* 详情屏（定义在后面） */

static void build_fn_tile(lv_obj_t *tile)
{
    /* ===== 总览屏：右上角一个入口 + 2×2 大卡，卡片占满剩下的高度 ===== */
    const int H = SCR_H - TOP_H - BOT_H;
    g_fn_ov = box_new(tile, 0, 0, SCR_W, H, 0, 0);
    label_new(g_fn_ov, 20, 9, 300, F22, C_TEXT, LV_TEXT_ALIGN_LEFT, "总览");
    lv_obj_t *more = box_new(g_fn_ov, SCR_W - 20 - 160, 3, 160, 38, 0, 10);
    label_new(more, 0, 7, 160, F20, C_ACCENT, LV_TEXT_ALIGN_RIGHT, "资源详情 >");
    lv_obj_add_flag(more, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(more, panel_btn_cb, LV_EVENT_CLICKED, (void *)(intptr_t)(BTN_FN_CARD + 0));

    int CW2 = (SCR_W - 20 - 15 - 20) / 2;             /* 372 */
    int CH2 = (H - 6 - 38 - 6 - 10 - 6) / 2;
    int y1 = 50, y2 = y1 + CH2 + 10;
    int x1 = 20, x2 = x1 + CW2 + 15;
    /* 圆环和左边的文字都按卡片的中心线上下对齐 */
    const int ARC = 110, AX = CW2 - 136, AY = (CH2 - ARC) / 2;
    const int LW = CW2 - 156, LY = (CH2 - 52) / 2;

    lv_obj_t *c_cpu = fn_bigcard(g_fn_ov, x1, y1, CW2, CH2, "CPU", 0);
    g_fn_cpu_arc = fn_arc(c_cpu, AX, AY, ARC, &g_fn_cpu_pct, "0%");
    g_fn_cpu_temp = label_new(c_cpu, 16, LY, LW, F20, C_DIM, LV_TEXT_ALIGN_LEFT, "温度 -");
    label_new(c_cpu, 16, LY + 34, LW, F16, C_DIM, LV_TEXT_ALIGN_LEFT, "处理器负载");

    lv_obj_t *c_mem = fn_bigcard(g_fn_ov, x2, y1, CW2, CH2, "内存", 1);
    g_fn_mem_arc = fn_arc(c_mem, AX, AY, ARC, &g_fn_mem_pct, "0%");
    g_fn_mem_used = label_new(c_mem, 16, LY, LW, F20, C_DIM, LV_TEXT_ALIGN_LEFT, "");
    label_new(c_mem, 16, LY + 34, LW, F16, C_DIM, LV_TEXT_ALIGN_LEFT, "已用 / 总量");

    lv_obj_t *c_disk = fn_bigcard(g_fn_ov, x1, y2, CW2, CH2, "存储", 2);
    g_fn_disk_arc = fn_arc(c_disk, AX, AY, ARC, &g_fn_disk_pct, "0%");
    g_fn_disk_list = label_new(c_disk, 16, LY, LW, F20, C_DIM, LV_TEXT_ALIGN_LEFT, "");
    label_new(c_disk, 16, LY + 34, LW, F16, C_DIM, LV_TEXT_ALIGN_LEFT, "磁盘占用");

    lv_obj_t *c_net = fn_bigcard(g_fn_ov, x2, y2, CW2, CH2, "网络", 3);
    g_fn_rx = label_new(c_net, 16, LY - 5, CW2 - 32, F22, C_TEXT, LV_TEXT_ALIGN_LEFT, "");
    g_fn_tx = label_new(c_net, 16, LY + 31, CW2 - 32, F22, C_TEXT, LV_TEXT_ALIGN_LEFT, "");

    build_fn_detail(tile);
}

/* ===== 详情屏：参考飞牛自带"资源监控"的布局 =====
 * 左边一栏是标签（处理器 / 内存 / 存储 / 网络）和返回按钮，右边是当前标签的内容。
 * 每一页由几张圆角信息卡组成：标题在上，内容是粗体的大数字、几项指标和实时走势图。
 * 数据来自飞牛上的 fnos-mon.py（每秒取一次），走势图保留最近一分半的变化。 */
typedef struct { fn_hist_t *s[2]; uint32_t color[2]; int pct; } fn_chart_t;   /* 走势图，最多两条曲线 */

typedef struct {
    lv_obj_t *dt;                       /* 详情容器 */
    lv_obj_t *online;                   /* 左栏里的在线状态 */
    lv_obj_t *tab[4], *page[4];         /* 左侧标签 / 右侧四页 */
    /* 处理器 */
    lv_obj_t *cpu_big, *cpu_temp, *cpu_load, *cpu_sub, *cpu_chart;
    lv_obj_t *core_slot[8], *core_pct[8], *core_bar[8], *core_fill[8], *core_name[8];
    int core_n;                         /* 现在排了几个核心 */
    /* 内存 */
    lv_obj_t *mem_big, *mem_used, *mem_avail, *mem_total, *mem_sub, *mem_chart;
    lv_obj_t *mem_seg[2], *mem_leg[3];  /* 分布条：已用、缓存两段；下面三段图例 */
    /* 存储 */
    struct { lv_obj_t *card, *name, *used, *temp, *bar, *fill, *pct; } vol[4];
    lv_obj_t *st_io, *st_rd, *st_wr, *st_chart;
    /* 网络 */
    lv_obj_t *net_rx, *net_tx, *net_chart, *net_total, *net_top;
} fn_detail_t;
static fn_detail_t g_fd;
static fn_chart_t g_fc_cpu, g_fc_mem, g_fc_net, g_fc_io;

#define FN_DT_H   (SCR_H - TOP_H - BOT_H)    /* 详情屏的高度，铺满顶栏以下的整个屏幕 */
#define FN_DT_X   156                        /* 右侧内容区的起点 */
#define FN_DT_W   (SCR_W - FN_DT_X - 12)     /* 右侧内容区的宽度 632 */

/* 纵轴上限取 1、2、5、10……这样的整数，刻度好读 */
static float fn_nice_ceil(float v)
{
    if (v <= 1.0f) return 1.0f;
    float p = 1.0f;
    while (p * 5.0f < v) p *= 10.0f;
    if (p * 2.0f >= v) return p * 2.0f;
    if (p * 5.0f >= v) return p * 5.0f;
    return p * 10.0f;
}

/* 走势图的画法：先画横向网格线，再把每条曲线下面的区域填成半透明色，最后画曲线本身 */
static void fn_chart_draw_cb(lv_event_t *e)
{
    lv_obj_t *obj = lv_event_get_target(e);
    fn_chart_t *ch = lv_event_get_user_data(e);
    lv_draw_ctx_t *ctx = lv_event_get_draw_ctx(e);
    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    int w = (int)(a.x2 - a.x1 + 1), h = (int)(a.y2 - a.y1 + 1);
    if (w < 8 || h < 8) return;

    lv_draw_line_dsc_t ln;
    lv_draw_line_dsc_init(&ln);
    ln.width = 1;
    ln.color = C(C_BORDER);
    lv_point_t p1, p2;
    for (int i = 1; i < 4; i++) {
        p1.x = a.x1; p1.y = a.y1 + (lv_coord_t)(h * i / 4);
        p2.x = a.x2; p2.y = p1.y;
        lv_draw_line(ctx, &ln, &p1, &p2);
    }

    pthread_mutex_lock(&g_fn_mu);
    float top = 100.0f;
    if (!ch->pct) {
        top = 1.0f;
        for (int k = 0; k < 2; k++) {
            fn_hist_t *s = ch->s[k];
            if (!s) continue;
            for (int i = 0; i < s->n; i++) if (s->v[i] > top) top = s->v[i];
        }
        top = fn_nice_ceil(top);
    }
    lv_draw_rect_dsc_t rd;
    lv_draw_rect_dsc_init(&rd);
    rd.bg_opa = LV_OPA_30;
    lv_area_t r;
    for (int pass = 0; pass < 2; pass++) {           /* 第一遍填面积，第二遍画线 */
        if (pass == 1) { ln.width = 2; ln.round_start = 1; ln.round_end = 1; }
        for (int k = 0; k < 2; k++) {
            fn_hist_t *s = ch->s[k];
            if (!s || s->n < 2) continue;
            lv_color_t col = lv_color_hex(ch->color[k]);
            if (pass == 0) rd.bg_color = col; else ln.color = col;
            for (int i = 0; i + 1 < s->n; i++) {
                int xa = (int)((long long)i * (w - 1) / (s->n - 1));
                int xb = (int)((long long)(i + 1) * (w - 1) / (s->n - 1));
                float va = s->v[i], vb = s->v[i + 1];
                if (va > top) va = top;
                if (vb > top) vb = top;
                if (pass == 1) {
                    p1.x = a.x1 + xa; p1.y = a.y1 + 1 + (lv_coord_t)((1.0f - va / top) * (h - 2));
                    p2.x = a.x1 + xb; p2.y = a.y1 + 1 + (lv_coord_t)((1.0f - vb / top) * (h - 2));
                    lv_draw_line(ctx, &ln, &p1, &p2);
                    continue;
                }
                for (int px = xa; px <= xb; px++) {
                    float t = xb > xa ? (float)(px - xa) / (xb - xa) : 0.0f;
                    float v = va + (vb - va) * t;
                    r.x1 = a.x1 + px; r.x2 = r.x1;
                    r.y1 = a.y1 + 1 + (lv_coord_t)((1.0f - v / top) * (h - 2));
                    r.y2 = a.y2;
                    lv_draw_rect(ctx, &rd, &r);
                }
            }
        }
    }
    pthread_mutex_unlock(&g_fn_mu);
}

static lv_obj_t *fn_chart_new(lv_obj_t *parent, int x, int y, int w, int h, fn_chart_t *desc)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_add_event_cb(o, fn_chart_draw_cb, LV_EVENT_DRAW_MAIN, desc);
    return o;
}

/* 百分比走势图左边的三个刻度 */
static void fn_chart_pct_labels(lv_obj_t *card, int y0, int h)
{
    label_new(card, 8, y0 - 4, 44, F16, C_DIM, LV_TEXT_ALIGN_RIGHT, "100%");
    label_new(card, 8, y0 + h / 2 - 10, 44, F16, C_DIM, LV_TEXT_ALIGN_RIGHT, "50%");
    label_new(card, 8, y0 + h - 20, 44, F16, C_DIM, LV_TEXT_ALIGN_RIGHT, "0");
}

/* 竖条：按百分比从下往上填充 */
static void fn_vbar_set(lv_obj_t *fill, int track_h, float pct)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    int hh = (int)(track_h * pct / 100.0f);
    if (hh > track_h) hh = track_h;
    lv_obj_set_pos(fill, 0, track_h - hh);
    lv_obj_set_size(fill, 16, hh);
}

/* 横条：按百分比从左往右填充（条的高度固定 12） */
static void fn_hbar_set(lv_obj_t *fill, int track_w, float pct)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    lv_obj_set_pos(fill, 0, 0);
    lv_obj_set_size(fill, (int)(track_w * pct / 100.0f), 12);
}

static void build_fn_detail(lv_obj_t *tile)
{
    memset(&g_fd, 0, sizeof(g_fd));
    g_fd.core_n = -1;
    g_fc_cpu = (fn_chart_t){ .s = { &g_fh_cpu, NULL }, .color = { C_ACCENT, 0 }, .pct = 1 };
    g_fc_mem = (fn_chart_t){ .s = { &g_fh_mem, NULL }, .color = { C_ACCENT, 0 }, .pct = 1 };
    g_fc_net = (fn_chart_t){ .s = { &g_fh_rx, &g_fh_tx }, .color = { C_ACCENT, C_ON_BD }, .pct = 0 };
    g_fc_io  = (fn_chart_t){ .s = { &g_fh_rd, &g_fh_wr }, .color = { C_ACCENT, C_ON_BD }, .pct = 0 };

    lv_obj_t *dt = box_new(tile, 0, 0, SCR_W, FN_DT_H, 0, 0);
    g_fd.dt = dt;

    /* 左栏：标题、在线状态、四个标签、返回按钮 */
    lv_obj_t *side = fn_card(dt, 12, 6, 128, FN_DT_H - 12, "");
    label_new(side, 16, 14, 96, F22, C_TEXT, LV_TEXT_ALIGN_LEFT, "资源监控");
    g_fd.online = label_new(side, 16, 46, 96, F16, C_ON_BD, LV_TEXT_ALIGN_LEFT, "在线");
    static const char *const FN_TAB[4] = { "处理器", "内存", "存储", "网络" };
    for (int i = 0; i < 4; i++)
        g_fd.tab[i] = btn_new(side, 8, 84 + i * 64, 112, 52, FN_TAB[i], F20, BTN_FN_TAB + i);
    btn_new(side, 8, FN_DT_H - 12 - 56, 112, 44, "返回概览", F20, BTN_FN_BACK);

    for (int i = 0; i < 4; i++) {
        g_fd.page[i] = box_new(dt, FN_DT_X, 0, FN_DT_W, FN_DT_H, 0, 0);
        lv_obj_add_flag(g_fd.page[i], LV_OBJ_FLAG_HIDDEN);
    }

    /* ---- 处理器 ---- */
    lv_obj_t *p = g_fd.page[0];
    lv_obj_t *c = fn_card(p, 0, 6, FN_DT_W, 104, "处理器");
    g_fd.cpu_sub = label_new(c, FN_DT_W - 400, 12, 384, F16, C_DIM, LV_TEXT_ALIGN_RIGHT, "");
    g_fd.cpu_big = label_new(c, 16, 38, 120, F36, C_TEXT, LV_TEXT_ALIGN_LEFT, "--");
    label_new(c, 140, 62, 80, F16, C_DIM, LV_TEXT_ALIGN_LEFT, "使用率");
    label_new(c, 230, 30, 140, F16, C_DIM, LV_TEXT_ALIGN_LEFT, "温度");
    g_fd.cpu_temp = label_new(c, 230, 54, 140, F20, C_TEXT, LV_TEXT_ALIGN_LEFT, "--");
    label_new(c, 384, 30, 232, F16, C_DIM, LV_TEXT_ALIGN_LEFT, "平均负载 1 / 5 / 15 分钟");
    g_fd.cpu_load = label_new(c, 384, 54, 232, F20, C_TEXT, LV_TEXT_ALIGN_LEFT, "--");

    /* 每一页的三张卡从上往下排，最后一张占满剩下的高度；多出来的高度主要给走势图 */
    c = fn_card(p, 0, 118, FN_DT_W, 140, "使用率走势");
    fn_chart_pct_labels(c, 40, 96);
    g_fd.cpu_chart = fn_chart_new(c, 60, 40, FN_DT_W - 76, 96, &g_fc_cpu);

    c = fn_card(p, 0, 270, FN_DT_W, FN_DT_H - 6 - 270, "各核心占用");
    for (int i = 0; i < 8; i++) {
        lv_obj_t *slot = box_new(c, 0, 36, 100, 104, 0, 0);   /* 每个核心一格：上面的百分比、中间的竖条、下面的名称 */
        g_fd.core_slot[i] = slot;
        g_fd.core_pct[i] = label_new(slot, 0, 0, 100, F16, C_TEXT, LV_TEXT_ALIGN_CENTER, "");
        g_fd.core_bar[i] = box_new(slot, 42, 24, 16, 56, C_BTN, 8);
        g_fd.core_fill[i] = box_new(g_fd.core_bar[i], 0, 0, 16, 0, C_ACCENT, 8);
        g_fd.core_name[i] = label_new(slot, 0, 86, 100, F16, C_DIM, LV_TEXT_ALIGN_CENTER, "");
        lv_obj_add_flag(slot, LV_OBJ_FLAG_HIDDEN);
    }

    /* ---- 内存 ---- */
    p = g_fd.page[1];
    c = fn_card(p, 0, 6, FN_DT_W, 104, "内存");
    g_fd.mem_sub = label_new(c, FN_DT_W - 400, 12, 384, F16, C_DIM, LV_TEXT_ALIGN_RIGHT, "");
    g_fd.mem_big = label_new(c, 16, 38, 120, F36, C_TEXT, LV_TEXT_ALIGN_LEFT, "--");
    label_new(c, 140, 62, 80, F16, C_DIM, LV_TEXT_ALIGN_LEFT, "使用率");
    label_new(c, 230, 30, 130, F16, C_DIM, LV_TEXT_ALIGN_LEFT, "已用");
    g_fd.mem_used = label_new(c, 230, 54, 140, F20, C_TEXT, LV_TEXT_ALIGN_LEFT, "--");
    label_new(c, 384, 30, 130, F16, C_DIM, LV_TEXT_ALIGN_LEFT, "可用");
    g_fd.mem_avail = label_new(c, 384, 54, 130, F20, C_TEXT, LV_TEXT_ALIGN_LEFT, "--");
    label_new(c, 524, 30, 92, F16, C_DIM, LV_TEXT_ALIGN_LEFT, "总量");
    g_fd.mem_total = label_new(c, 524, 54, 92, F20, C_TEXT, LV_TEXT_ALIGN_LEFT, "--");

    c = fn_card(p, 0, 118, FN_DT_W, 104, "内存分布");
    lv_obj_t *track = box_new(c, 16, 44, FN_DT_W - 32, 18, C_BTN, 9);
    g_fd.mem_seg[0] = box_new(track, 0, 0, 0, 18, C_ACCENT, 9);      /* 已用 */
    g_fd.mem_seg[1] = box_new(track, 0, 0, 0, 18, C_ON_BD, 9);       /* 缓存和缓冲；剩下的就是可用 */
    g_fd.mem_leg[0] = label_new(c, 16, 72, 200, F16, C_DIM, LV_TEXT_ALIGN_LEFT, "");
    g_fd.mem_leg[1] = label_new(c, 226, 72, 200, F16, C_DIM, LV_TEXT_ALIGN_LEFT, "");
    g_fd.mem_leg[2] = label_new(c, 436, 72, 180, F16, C_DIM, LV_TEXT_ALIGN_LEFT, "");

    c = fn_card(p, 0, 234, FN_DT_W, FN_DT_H - 6 - 234, "使用率走势");
    fn_chart_pct_labels(c, 40, 136);
    g_fd.mem_chart = fn_chart_new(c, 60, 40, FN_DT_W - 76, 136, &g_fc_mem);

    /* ---- 存储 ---- */
    p = g_fd.page[2];
    for (int i = 0; i < 4; i++) {
        lv_obj_t *v = fn_card(p, 0, 0, FN_DT_W, 74, "");
        g_fd.vol[i].card = v;
        g_fd.vol[i].name = label_new(v, 16, 10, 110, F22, C_TEXT, LV_TEXT_ALIGN_LEFT, "");
        g_fd.vol[i].used = label_new(v, 132, 17, 330, F16, C_DIM, LV_TEXT_ALIGN_LEFT, "");
        g_fd.vol[i].temp = label_new(v, FN_DT_W - 96, 15, 80, F20, C_DIM, LV_TEXT_ALIGN_RIGHT, "");
        g_fd.vol[i].bar = box_new(v, 16, 46, FN_DT_W - 100, 12, C_BTN, 6);
        g_fd.vol[i].fill = box_new(g_fd.vol[i].bar, 0, 0, 0, 12, C_ACCENT, 6);
        g_fd.vol[i].pct = label_new(v, FN_DT_W - 92, 39, 76, F20, C_TEXT, LV_TEXT_ALIGN_RIGHT, "");
        lv_obj_add_flag(v, LV_OBJ_FLAG_HIDDEN);
    }
    g_fd.st_io = fn_card(p, 0, 0, FN_DT_W, 0, "磁盘读写速度");
    g_fd.st_rd = label_new(g_fd.st_io, 250, 12, 170, F20, C_ACCENT, LV_TEXT_ALIGN_RIGHT, "");
    g_fd.st_wr = label_new(g_fd.st_io, FN_DT_W - 196, 12, 180, F20, C_ON_BD, LV_TEXT_ALIGN_RIGHT, "");
    g_fd.st_chart = fn_chart_new(g_fd.st_io, 60, 40, FN_DT_W - 76, 40, &g_fc_io);

    /* ---- 网络 ---- */
    p = g_fd.page[3];
    c = fn_card(p, 0, 6, FN_DT_W, 104, "网络");
    label_new(c, 16, 38, 100, F16, C_DIM, LV_TEXT_ALIGN_LEFT, "接收");
    g_fd.net_rx = label_new(c, 16, 56, 290, F36, C_ACCENT, LV_TEXT_ALIGN_LEFT, "--");
    label_new(c, 322, 38, 100, F16, C_DIM, LV_TEXT_ALIGN_LEFT, "发送");
    g_fd.net_tx = label_new(c, 322, 56, 294, F36, C_ON_BD, LV_TEXT_ALIGN_LEFT, "--");
    c = fn_card(p, 0, 118, FN_DT_W, 224, "流量走势");
    label_new(c, FN_DT_W - 150, 12, 58, F16, C_ACCENT, LV_TEXT_ALIGN_RIGHT, "接收");
    label_new(c, FN_DT_W - 80, 12, 58, F16, C_ON_BD, LV_TEXT_ALIGN_RIGHT, "发送");
    g_fd.net_top = label_new(c, 8, 36, 44, F16, C_DIM, LV_TEXT_ALIGN_RIGHT, "");
    label_new(c, 8, 196, 44, F16, C_DIM, LV_TEXT_ALIGN_RIGHT, "0");
    g_fd.net_chart = fn_chart_new(c, 60, 40, FN_DT_W - 76, 176, &g_fc_net);
    c = fn_card(p, 0, 350, FN_DT_W, FN_DT_H - 6 - 350, "");
    g_fd.net_total = label_new(c, 16, 22, FN_DT_W - 32, F20, C_DIM, LV_TEXT_ALIGN_LEFT, "");

    g_fn_view = 0;
    lv_obj_add_flag(dt, LV_OBJ_FLAG_HIDDEN);
}

static void fn_view_show(int v)
{
    g_fn_view = v;
    if (g_fn_ov) { if (v == 0) lv_obj_clear_flag(g_fn_ov, LV_OBJ_FLAG_HIDDEN); else lv_obj_add_flag(g_fn_ov, LV_OBJ_FLAG_HIDDEN); }
    if (g_fd.dt) { if (v == 1) lv_obj_clear_flag(g_fd.dt, LV_OBJ_FLAG_HIDDEN); else lv_obj_add_flag(g_fd.dt, LV_OBJ_FLAG_HIDDEN); }
}

static void fn_update_detail(const fn_info_t *s);

static void fn_update(void)
{
    if (!g_fn_ov) return;
    fn_info_t s;
    pthread_mutex_lock(&g_fn_mu); s = g_fn; pthread_mutex_unlock(&g_fn_mu);
    char buf[256];
    if (!s.online) {
        lv_obj_set_style_text_color(g_fn_cpu_temp, C(C_WARN), 0);
        label_set(g_fn_cpu_temp, "飞牛离线");
        label_set(g_fn_mem_used, "--");
        label_set(g_fn_disk_list, "--");
        label_set(g_fn_rx, "接收 --"); label_set(g_fn_tx, "发送 --");
        if (g_fn_cpu_arc) lv_arc_set_value(g_fn_cpu_arc, 0);
        if (g_fn_mem_arc) lv_arc_set_value(g_fn_mem_arc, 0);
        if (g_fn_disk_arc) lv_arc_set_value(g_fn_disk_arc, 0);
        label_set(g_fn_cpu_pct, "--"); label_set(g_fn_mem_pct, "--"); label_set(g_fn_disk_pct, "--");
    } else {
        lv_obj_set_style_text_color(g_fn_cpu_temp, C(C_DIM), 0);
        int cpu = atoi(s.cpu); if (cpu < 0) cpu = 0; if (cpu > 100) cpu = 100;
        int mp = atoi(s.mem_pct); if (mp < 0) mp = 0; if (mp > 100) mp = 100;
        int dp = s.ndisk > 0 ? atoi(s.disks[0].pct) : 0; if (dp < 0) dp = 0; if (dp > 100) dp = 100;
        if (g_fn_cpu_arc) lv_arc_set_value(g_fn_cpu_arc, cpu);
        snprintf(buf, sizeof(buf), "%d%%", cpu); label_set(g_fn_cpu_pct, buf);
        snprintf(buf, sizeof(buf), "温度 %s℃", s.cpu_temp[0] ? s.cpu_temp : "-"); label_set(g_fn_cpu_temp, buf);
        if (g_fn_mem_arc) lv_arc_set_value(g_fn_mem_arc, mp);
        snprintf(buf, sizeof(buf), "%d%%", mp); label_set(g_fn_mem_pct, buf);
        snprintf(buf, sizeof(buf), "%s / %s GB", s.mem_used, s.mem_total); label_set(g_fn_mem_used, buf);
        if (g_fn_disk_arc) lv_arc_set_value(g_fn_disk_arc, dp);
        snprintf(buf, sizeof(buf), "%d%%", dp); label_set(g_fn_disk_pct, buf);
        if (s.ndisk > 0) snprintf(buf, sizeof(buf), "%s 已用 %s%%", s.disks[0].mount, s.disks[0].pct);
        else snprintf(buf, sizeof(buf), "--");
        label_set(g_fn_disk_list, buf);
        snprintf(buf, sizeof(buf), "接收 %s KB/s", s.net_rx); label_set(g_fn_rx, buf);
        snprintf(buf, sizeof(buf), "发送 %s KB/s", s.net_tx); label_set(g_fn_tx, buf);
    }
    fn_update_detail(&s);
}

/* 速度的单位：KB/s、MB/s 或 GB/s */
static void fn_fmt_rate(float kb, char *out, int cap)
{
    if (kb < 1024.0f) snprintf(out, cap, "%.1f KB/s", kb);
    else if (kb < 1048576.0f) snprintf(out, cap, "%.2f MB/s", kb / 1024.0f);
    else snprintf(out, cap, "%.2f GB/s", kb / 1048576.0f);
}

/* 走势图纵轴上限的简写：500K、1.0M */
static void fn_fmt_scale(float v, char *out, int cap)
{
    if (v < 1000.0f) snprintf(out, cap, "%.0fK", v);
    else if (v < 1048576.0f) snprintf(out, cap, "%.1fM", v / 1024.0f);
    else snprintf(out, cap, "%.1fG", v / 1048576.0f);
}

static void fn_update_detail(const fn_info_t *s)
{
    char b[128];
    if (!g_fd.dt) return;
    int on = s->online;
    label_set(g_fd.online, on ? "在线" : "离线");
    lv_obj_set_style_text_color(g_fd.online, C(on ? C_ON_BD : C_WARN), 0);
    for (int i = 0; i < 4; i++) {
        if (g_fn_view != 1) continue;
        lv_obj_t *pg = g_fd.page[i];
        if (i == g_fn_dt_kind) lv_obj_clear_flag(pg, LV_OBJ_FLAG_HIDDEN); else lv_obj_add_flag(pg, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_bg_color(g_fd.tab[i], C(i == g_fn_dt_kind ? C_BTN_PR : C_BTN), 0);
    }

    /* ---- 处理器 ---- */
    if (on) {
        snprintf(b, sizeof(b), "%s%%", s->cpu); label_set(g_fd.cpu_big, b);
        snprintf(b, sizeof(b), s->cpu_temp[0] ? "%s℃" : "--", s->cpu_temp); label_set(g_fd.cpu_temp, b);
        snprintf(b, sizeof(b), "%s / %s / %s", s->load1, s->load5, s->load15); label_set(g_fd.cpu_load, b);
        snprintf(b, sizeof(b), "已运行 %s", s->up); label_set(g_fd.cpu_sub, b);
        float core[8];
        int n = 0;
        for (const char *p = s->cores; n < 8 && *p;) {
            core[n++] = (float)atof(p);
            p = strchr(p, ',');
            if (!p) break;
            p++;
        }
        if (n != g_fd.core_n) {                 /* 核心数变了才重新排版 */
            g_fd.core_n = n;
            int sw = n > 0 ? (FN_DT_W - 32) / n : 0;
            for (int i = 0; i < 8; i++) {
                if (i >= n) { lv_obj_add_flag(g_fd.core_slot[i], LV_OBJ_FLAG_HIDDEN); continue; }
                lv_obj_clear_flag(g_fd.core_slot[i], LV_OBJ_FLAG_HIDDEN);
                lv_obj_set_pos(g_fd.core_slot[i], 16 + sw * i + (sw - 100) / 2, 36);
                snprintf(b, sizeof(b), "核心 %d", i + 1); label_set(g_fd.core_name[i], b);
            }
        }
        for (int i = 0; i < n; i++) {
            snprintf(b, sizeof(b), "%.0f%%", core[i]); label_set(g_fd.core_pct[i], b);
            fn_vbar_set(g_fd.core_fill[i], 56, core[i]);
        }
    } else {
        label_set(g_fd.cpu_big, "--"); label_set(g_fd.cpu_temp, "--"); label_set(g_fd.cpu_load, "--"); label_set(g_fd.cpu_sub, "");
        for (int i = 0; i < 8; i++) lv_obj_add_flag(g_fd.core_slot[i], LV_OBJ_FLAG_HIDDEN);
    }

    /* ---- 内存 ---- */
    if (on) {
        float total = (float)atof(s->mem_total), used = (float)atof(s->mem_used), cached = (float)atof(s->mem_cached);
        snprintf(b, sizeof(b), "%s%%", s->mem_pct); label_set(g_fd.mem_big, b);
        snprintf(b, sizeof(b), "%s GB", s->mem_used); label_set(g_fd.mem_used, b);
        snprintf(b, sizeof(b), "%s GB", s->mem_avail); label_set(g_fd.mem_avail, b);
        snprintf(b, sizeof(b), "%s GB", s->mem_total); label_set(g_fd.mem_total, b);
        snprintf(b, sizeof(b), "缓存 %s GB    交换分区 %s / %s GB", s->mem_cached, s->swap_used, s->swap_total);
        label_set(g_fd.mem_sub, b);
        int tw = FN_DT_W - 32;
        int wu = total > 0 ? (int)(tw * used / total) : 0;
        int wc = total > 0 ? (int)(tw * cached / total) : 0;
        if (wu > tw) wu = tw;
        if (wu + wc > tw) wc = tw - wu;
        lv_obj_set_pos(g_fd.mem_seg[0], 0, 0); lv_obj_set_size(g_fd.mem_seg[0], wu, 18);
        lv_obj_set_pos(g_fd.mem_seg[1], wu, 0); lv_obj_set_size(g_fd.mem_seg[1], wc, 18);
        snprintf(b, sizeof(b), "已用 %s GB", s->mem_used); label_set(g_fd.mem_leg[0], b);
        snprintf(b, sizeof(b), "缓存 %s GB", s->mem_cached); label_set(g_fd.mem_leg[1], b);
        snprintf(b, sizeof(b), "可用 %s GB", s->mem_avail); label_set(g_fd.mem_leg[2], b);
    } else {
        label_set(g_fd.mem_big, "--"); label_set(g_fd.mem_used, "--"); label_set(g_fd.mem_avail, "--");
        label_set(g_fd.mem_total, "--"); label_set(g_fd.mem_sub, "");
        for (int i = 0; i < 3; i++) label_set(g_fd.mem_leg[i], "");
        lv_obj_set_size(g_fd.mem_seg[0], 0, 18); lv_obj_set_size(g_fd.mem_seg[1], 0, 18);
    }

    /* ---- 存储 ---- */
    int n = on ? s->ndisk : 0;
    if (n > 4) n = 4;
    for (int i = 0; i < 4; i++) {
        if (i >= n) { lv_obj_add_flag(g_fd.vol[i].card, LV_OBJ_FLAG_HIDDEN); continue; }
        lv_obj_t *v = g_fd.vol[i].card;
        lv_obj_clear_flag(v, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_pos(v, 0, 6 + i * 82);
        label_set(g_fd.vol[i].name, !strcmp(s->disks[i].mount, "/") ? "系统盘 /" : s->disks[i].mount);
        snprintf(b, sizeof(b), "已用 %s GB / 总量 %s GB", s->disks[i].used, s->disks[i].total); label_set(g_fd.vol[i].used, b);
        snprintf(b, sizeof(b), s->disks[i].temp[0] ? "%s℃" : "", s->disks[i].temp); label_set(g_fd.vol[i].temp, b);
        float pct = (float)atof(s->disks[i].pct);
        snprintf(b, sizeof(b), "%.0f%%", pct); label_set(g_fd.vol[i].pct, b);
        fn_hbar_set(g_fd.vol[i].fill, FN_DT_W - 100, pct);
        lv_obj_set_style_bg_color(g_fd.vol[i].fill, C(pct >= 90 ? C_WARN : pct >= 80 ? C_AMBER : C_ACCENT), 0);
    }
    int ioy = 6 + n * 82 + 8;                     /* 读写速度卡片排在各个卷下面，占满剩余高度 */
    int ioh = FN_DT_H - 6 - ioy;
    if (ioh < 56) ioh = 56;
    lv_obj_set_pos(g_fd.st_io, 0, ioy);
    lv_obj_set_size(g_fd.st_io, FN_DT_W, ioh);
    if (ioh >= 92) {
        lv_obj_clear_flag(g_fd.st_chart, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_size(g_fd.st_chart, FN_DT_W - 76, ioh - 52);
    } else {
        lv_obj_add_flag(g_fd.st_chart, LV_OBJ_FLAG_HIDDEN);
    }
    if (on) {
        char br[48], bw[48];
        fn_fmt_rate((float)atof(s->disk_rd), br, sizeof(br));
        fn_fmt_rate((float)atof(s->disk_wr), bw, sizeof(bw));
        snprintf(b, sizeof(b), "读取 %s", br); label_set(g_fd.st_rd, b);
        snprintf(b, sizeof(b), "写入 %s", bw); label_set(g_fd.st_wr, b);
    } else {
        label_set(g_fd.st_rd, ""); label_set(g_fd.st_wr, "");
    }

    /* ---- 网络 ---- */
    if (on) {
        fn_fmt_rate((float)atof(s->net_rx), b, sizeof(b)); label_set(g_fd.net_rx, b);
        fn_fmt_rate((float)atof(s->net_tx), b, sizeof(b)); label_set(g_fd.net_tx, b);
        snprintf(b, sizeof(b), "开机以来累计    接收 %s GB    发送 %s GB", s->rx_total, s->tx_total);
        label_set(g_fd.net_total, b);
    } else {
        label_set(g_fd.net_rx, "--"); label_set(g_fd.net_tx, "--"); label_set(g_fd.net_total, "");
    }

    /* 只刷新正在看的那一页的走势图 */
    if (g_fn_view != 1 || !on) return;
    lv_obj_t *ch = NULL;
    if (g_fn_dt_kind == 0) ch = g_fd.cpu_chart;
    else if (g_fn_dt_kind == 1) ch = g_fd.mem_chart;
    else if (g_fn_dt_kind == 2) ch = g_fd.st_chart;
    else {
        ch = g_fd.net_chart;
        float top = 1.0f;                         /* 左上角标出纵轴上限 */
        pthread_mutex_lock(&g_fn_mu);
        for (int i = 0; i < g_fh_rx.n; i++) if (g_fh_rx.v[i] > top) top = g_fh_rx.v[i];
        for (int i = 0; i < g_fh_tx.n; i++) if (g_fh_tx.v[i] > top) top = g_fh_tx.v[i];
        pthread_mutex_unlock(&g_fn_mu);
        fn_fmt_scale(fn_nice_ceil(top), b, sizeof(b)); label_set(g_fd.net_top, b);
    }
    if (ch && !lv_obj_has_flag(ch, LV_OBJ_FLAG_HIDDEN)) lv_obj_invalidate(ch);
}

static void timer_fn(lv_timer_t *t)
{
    LV_UNUSED(t);
    if (page_kind() != PK_FN) return;
    fn_update();
}

static void fn_detail_show(int k)
{
    if (!g_fd.dt || k < 0 || k > 3) return;
    g_fn_dt_kind = k;
    fn_view_show(1);
    fn_update();
}

/* ---------- 循环翻页 ----------
   第一页的前一页是最后一页，最后一页的下一页是第一页。拖出边界超过 12 像素才算（界面库对拖出边界的距离压得很小，一次很长的拖动也只有二三十像素）。 */
static int g_tv_wrap;            /* 这次拖动松手后要不要跳页：1 跳到最后一页，-1 跳到第一页，0 不跳 */
static int g_tv_wrap_dbg;        /* 调试 */
static uint32_t g_tv_up_ms;      /* 手指松开的时刻 */

/* 每 50 毫秒看一次。手指还按着时只判断要不要跳，松手后才跳。
   在第一页按下并把手指向右拖（内容拖不出左边界），松手后跳到最后一页；在最后一页按下并向左拖，松手后跳到第一页。
   按下时所在的页才算数：从第二页往右拖回来的途中即使经过第一页，也不会跳到最后一页。
   拖动不到 80 像素、或者主要是上下方向的拖动，都不算。 */
static void tv_loop_check(void)
{
    static int was_down;
    if (g_npages < 2) return;
    int max = (g_npages - 1) * SCR_W;
    if (t_down) {
        if (!was_down) { g_drag_x0 = t_x; g_drag_y0 = t_y; g_drag_page = g_page; }   /* 刚按下：记下位置和所在的页 */
        was_down = 1;
        int sx = (int)lv_obj_get_scroll_x(g_tv);  /* 已经向右滚过的距离：第一页是 0，每翻一页增加一屏的宽度 */
        int dx = t_x - g_drag_x0, dy = t_y - g_drag_y0;
        g_tv_wrap = 0;
        if (g_drag_page == 0 && sx < 12 && dx > 80 && dx > LV_ABS(dy) * 2) g_tv_wrap = 1;
        else if (g_drag_page == g_npages - 1 && sx > max - 12 && dx < -80 && -dx > LV_ABS(dy) * 2) g_tv_wrap = -1;
        if (g_tv_wrap != g_tv_wrap_dbg) {          /* 调试：环境变量 XZ_CLICKDBG */
            g_tv_wrap_dbg = g_tv_wrap;
            if (getenv("XZ_CLICKDBG")) printf("[LOOP] page=%d sx=%d dx=%d dy=%d wrap=%d\n", g_drag_page, sx, dx, dy, g_tv_wrap);
        }
        return;
    }
    if (was_down) {                              /* 手指刚松开：界面库还会做回弹和惯性滑动，马上跳页会被它带偏到相邻的页 */
        was_down = 0;
        g_tv_up_ms = now_ms();
        return;
    }
    if (!g_tv_wrap) return;
    uint32_t since = now_ms() - g_tv_up_ms;      /* 等它做完：至少 150 毫秒，最长 1.5 秒 */
    if (since < 150 || (lv_anim_get(g_tv, NULL) && since < 1500)) return;
    lv_obj_set_tile_id(g_tv, g_tv_wrap > 0 ? g_npages - 1 : 0, 0, LV_ANIM_OFF);
    g_tv_wrap = 0;
}

static void build_pages(void)
{
    int cur = g_page;
    panel_close();
    if (g_tv) { lv_obj_del(g_tv); g_tv = NULL; }   /* 卡片等都挂在它下面，一起删除 */
    g_ha_empty = NULL;
    g_ha_cont = NULL;
    g_pc_state = g_pc_name = g_pc_up = g_pc_bat = g_pc_disk_title = NULL;
    g_pc_cpu_arc = g_pc_mem_arc = g_pc_gpu_arc = g_pc_disk_arc = NULL;
    g_pc_cpu_pct = g_pc_mem_pct = g_pc_gpu_pct = g_pc_disk_pct = NULL;
    g_pc_cpu_l1 = g_pc_cpu_l2 = g_pc_mem_l1 = g_pc_mem_l2 = NULL;
    g_pc_gpu_l1 = g_pc_gpu_l2 = g_pc_disk_l1 = g_pc_disk_l2 = NULL;
    g_pc_net_l1 = g_pc_net_l2 = g_pc_pcount = NULL;
    memset(g_pc_pname, 0, sizeof(g_pc_pname));
    memset(g_pc_pcpu, 0, sizeof(g_pc_pcpu));
    memset(g_pc_pmem, 0, sizeof(g_pc_pmem));
    g_fn_up = g_fn_cpu_pct = g_fn_cpu_temp = g_fn_mem_pct = g_fn_mem_used = NULL;
    g_fn_rx = g_fn_tx = g_fn_disk_list = g_fn_disk2 = NULL;
    g_fn_cpu_arc = g_fn_mem_arc = g_fn_disk_arc = g_fn_disk_pct = NULL;
    g_fn_ov = NULL;
    g_dlg_log = NULL;
    g_dlg_state_lbl = NULL;
    memset(&g_fd, 0, sizeof(g_fd));      /* 详情页的控件全部作废（指针清零） */
    g_fd.core_n = -1;
    g_fn_view = 0; g_fn_dt_kind = 0;
    g_card_n = 0;
    /* 设置页上的控件随页面一起删除了，指针要清掉 */
    g_set_wifi_val = NULL;
    g_set_loud_sw = g_set_led_sw = g_set_loud_st = g_set_led_st = NULL;
    memset(g_set_scr_btn, 0, sizeof(g_set_scr_btn));
    memset(g_set_bri_btn, 0, sizeof(g_set_bri_btn));

    g_tv = lv_tileview_create(g_scr);
    lv_obj_remove_style_all(g_tv);
    lv_obj_set_pos(g_tv, 0, TOP_H);
    lv_obj_set_size(g_tv, SCR_W, SCR_H - TOP_H - BOT_H);
    lv_obj_set_scrollbar_mode(g_tv, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(g_tv, on_tile_changed, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_update_layout(g_tv);     /* 先把刚设置的尺寸落实 */

    /* 页面顺序见 g_pk：第 0 页是智能家居，中间依次是配置了地址的飞牛信息、电脑信息，最后一页是设置 */
    int col = 0;
    lv_obj_t *t = tile_new(col, g_npages > 1 ? LV_DIR_HOR : LV_DIR_RIGHT);   /* 第一页：向右拖出边界后跳到最后一页 */
    build_ha_tile(t);
    if (page_of(PK_FN) > col) { col++; t = tile_new(col, LV_DIR_HOR); build_fn_tile(t); }
    if (page_of(PK_PC) > col) { col++; t = tile_new(col, LV_DIR_HOR); build_pc_tile(t); }
    if (page_of(PK_SET) > col) { col++; t = tile_new(col, LV_DIR_HOR); build_set_tile(t); }
    col++;
    t = tile_new(col, LV_DIR_HOR);             /* 最后一页：向左拖出边界后跳到第一页 */
    build_dialog_tile(t);

    if (cur < 0 || cur >= g_npages) cur = 0;
    lv_obj_set_tile_id(g_tv, cur, 0, LV_ANIM_OFF);
    g_page = cur;
    lv_obj_update_layout(g_scr);  /* 让刚建的控件坐标立即生效 */
    header_update();
    cards_update();
    pc_update();
    fn_update();
}

static void ha_sync(void)
{
    if (!ha_take_dirty()) return;
    int old_n = g_n;
    g_n = ha_snapshot(&g_tab);
    /* 第一次同步不管设备数变没变都要搭页面：HA 连不上时前后都是 0 个设备，以前这时不建页面，
       屏上只剩顶栏和底栏，看起来像死机（2026-12-19 设备 .60 实测） */
    static int built;
    int first = !built;
    built = 1;
    if (first || g_n != old_n) {
        build_pages();
        return;
    }
    cards_update();
    panel_refresh();
}

static void timer_ha(lv_timer_t *t) { LV_UNUSED(t); ha_sync(); }

/* 顶栏、底栏（不随翻页变化的部分） */
static void build_static(void)
{
    g_scr = lv_scr_act();
    lv_obj_remove_style_all(g_scr);
    lv_obj_set_style_bg_color(g_scr, C(C_BG), 0);
    lv_obj_set_style_bg_opa(g_scr, LV_OPA_COVER, 0);
    lv_obj_set_style_text_font(g_scr, &g_fonts[F22], 0);
    lv_obj_set_style_text_color(g_scr, C(C_TEXT), 0);
    lv_obj_clear_flag(g_scr, LV_OBJ_FLAG_SCROLLABLE);
    printf("  screen ok\n");

    lv_obj_t *top = box_new(g_scr, 0, 0, SCR_W, TOP_H, C_PANEL, 0);   /* 顶栏：一条淡淡的玻璃 */
    printf("  top box ok\n");
    g_title = label_new(top, 20, 12, 0, F26, C_TEXT, LV_TEXT_ALIGN_LEFT, "智能家居");
    printf("  title label ok\n");
    g_sub = label_new(top, 160, 19, 0, F20, C_ACCENT, LV_TEXT_ALIGN_LEFT, "");
    lv_obj_add_flag(g_sub, LV_OBJ_FLAG_HIDDEN);
    g_dotbox = box_new(top, 260, 25, 150, 8, 0, 0);      /* 3 个圆点居中在标题和时钟之间 */
    g_clock = label_new(top, 280, 10, 240, F30, C_TEXT, LV_TEXT_ALIGN_CENTER, "--:--");
    printf("  header labels ok\n");

    /* WiFi 信号格（4 根，越高信号越强） */
    static const int hs[4] = { 5, 9, 13, 17 };
    for (int i = 0; i < 4; i++)
        g_wifi[i] = box_new(top, 652 + i * 6, 37 - hs[i], 4, hs[i], C_TEXT, 1);

    /* 电池：外框 + 电量填充 + 百分比；充电时变绿并显示"充" */
    g_chg = label_new(top, 676, 18, 0, F20, C_ON_BD, LV_TEXT_ALIGN_LEFT, "充");
    lv_obj_add_flag(g_chg, LV_OBJ_FLAG_HIDDEN);
    g_batt_out = box_new(top, 700, 20, 32, 18, 0, 3);
    lv_obj_set_style_border_width(g_batt_out, 2, 0);
    lv_obj_set_style_border_color(g_batt_out, C(C_TEXT), 0);
    lv_obj_set_style_border_opa(g_batt_out, LV_OPA_COVER, 0);
    g_batt_fill = box_new(g_batt_out, 0, 0, 0, 14, C_TEXT, 1);
    box_new(top, 733, 26, 3, 6, C_TEXT, 1);      /* 电池正极小凸起 */
    g_batt_lbl = label_new(top, 740, 18, 0, F20, C_TEXT, LV_TEXT_ALIGN_LEFT, "--");
    printf("  wifi/battery ok\n");

    /* 浮动音量条：按音量键时弹出，3 秒后隐藏（默认隐藏） */
    g_volpop = box_new(g_scr, 200, SCR_H - 140, 400, 76, C_PANEL, 12);
    obj_set_glass(g_volpop);
    g_volpop_lbl = label_new(g_volpop, 16, 8, 368, F22, C_TEXT, LV_TEXT_ALIGN_CENTER, "音量 100%");
    box_new(g_volpop, 16, 44, VOLPOP_TRACK_W, 16, C_BTN, 8);           /* 槽 */
    g_volpop_bar = box_new(g_volpop, 16, 44, VOLPOP_TRACK_W, 16, C_ACCENT, 8);  /* 填充 */
    lv_obj_add_flag(g_volpop, LV_OBJ_FLAG_HIDDEN);
    printf("  top bar ok\n");
}

/* 调试：把控件树和实际坐标打出来（XZ_DEBUG=1），排查布局问题 */
static void dump_tree(lv_obj_t *o, int depth)
{
    if (depth > 3) return;
    printf("%*s- (%d,%d) %dx%d%s\n", depth * 2, "",
           (int)lv_obj_get_x(o), (int)lv_obj_get_y(o),
           (int)lv_obj_get_width(o), (int)lv_obj_get_height(o),
           lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN) ? " HIDDEN" : "");
    for (uint32_t i = 0; i < lv_obj_get_child_cnt(o); i++)
        dump_tree(lv_obj_get_child(o, i), depth + 1);
}

static void dump_layout(void)
{
    printf("--- layout: page=%d, tileview scroll x=%d y=%d ---\n",
           g_page, (int)lv_obj_get_scroll_x(g_tv), (int)lv_obj_get_scroll_y(g_tv));
    dump_tree(g_scr, 0);
}

/* 设备上没有调试器：崩溃时把调用栈地址打出来，再在电脑上用 addr2line 对回源码行 */
static void crash_handler(int sig, siginfo_t *si, void *uc)
{
    ucontext_t *u = (ucontext_t *)uc;
    /* 只取寄存器直接打印：这里不能调用会加锁的函数（printf 里可能拿锁），所以用 write */
    char msg[256];
    int n = snprintf(msg, sizeof(msg),
                     "\nCRASH sig=%d fault=%p pc=%p lr=%p sp=%p r0=%p r1=%p r2=%p\n",
                     sig, si->si_addr,
                     (void *)u->uc_mcontext.arm_pc, (void *)u->uc_mcontext.arm_lr,
                     (void *)u->uc_mcontext.arm_sp,
                     (void *)u->uc_mcontext.arm_r0, (void *)u->uc_mcontext.arm_r1,
                     (void *)u->uc_mcontext.arm_r2);
    if (write(1, msg, (size_t)n) < 0) { /* 忽略 */ }
    _exit(99);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    g_perf_on = getenv("XZ_PERF") != NULL;
    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);

    if (fb_open()) return 1;
    /* 原厂桌面被替身程序顶替时（见"替身模式"一节），屏幕由 xzui 接管 */
    g_stub = launcher_is_stub();
    printf("stub mode %s\n", g_stub ? "on" : "off (stock launcher is running)");
    if (g_stub) fb_takeover();
    if (font_init()) return 1;

    lv_init();
    printf("lv_init ok\n");
    lv_disp_draw_buf_init(&g_draw_buf, g_back, NULL, SCR_W * SCR_H);
    lv_disp_drv_init(&g_disp_drv);
    g_disp_drv.hor_res = SCR_W;
    g_disp_drv.ver_res = SCR_H;
    g_disp_drv.flush_cb = flush_cb;
    g_disp_drv.draw_buf = &g_draw_buf;
    lv_disp_drv_register(&g_disp_drv);

    lv_indev_drv_t idrv;
    lv_indev_drv_init(&idrv);
    idrv.type = LV_INDEV_TYPE_POINTER;
    idrv.read_cb = indev_read;
    lv_indev_drv_register(&idrv);
    printf("disp/indev ok\n");

    build_static();
    printf("static ui ok\n");
    lv_timer_create(timer_ha, 300, NULL);
    lv_timer_create(timer_clock, 1000, NULL);
    lv_timer_create(timer_cover, 50, NULL);    /* 每 50ms 全屏重绘覆盖 launcher（拉高频，缩短翻页动画露出窗口） */
    lv_timer_create(timer_keepalive, 2000, NULL);  /* 每 2s 保活背光+喂流，压制原厂休眠/屏保 */
    lv_timer_create(timer_sysinfo, 5000, NULL);
    lv_timer_create(timer_pc, 3000, NULL);      /* 电脑信息定时刷新 */
    lv_timer_create(timer_fn, 1000, NULL);      /* 飞牛信息每秒刷新（走势图每秒进一个点） */
    lv_timer_create(timer_settings, 300, NULL); /* 设置页和 Wi-Fi 列表的刷新 */
    if (g_stub) lv_timer_create(timer_dialog, 200, NULL);   /* 替身模式：对话页的刷新 */
    printf("timers ok\n");
    /* 麦克风输入模式设 i2s（板载麦走 i2s；默认 hdmi 会让语音唤醒收不到声音） */
    system("tinymix \"audio input mode switch\" i2s >/dev/null 2>&1");
    printf("sysinfo ok\n");
    lv_refr_now(NULL);            /* 先把顶栏和底栏画出来，不用等 HA */
    printf("first refresh ok\n");
    g_mod_on = access(XZMOD_FILE, R_OK) == 0;    /* 有占位模块文件才用"让 launcher 停止重画"的办法 */
    printf("module mode %s\n", g_mod_on ? "on" : "off (no " XZMOD_FILE ")");
    mod_ensure();
    {   /* 盯着 launcher 翻页、翻页后立刻补帧的线程。替身模式下原厂桌面不运行，没有人翻页，
           这个线程每毫秒查询一次显示位置只会白白占用处理器，所以不启动 */
        pthread_t tid;
        if (!g_stub && pthread_create(&tid, NULL, cover_thread, NULL) == 0) { pthread_detach(tid); printf("cover thread ok\n"); }
    }

    g_tfd = open(TOUCH_DEV, O_RDONLY | O_NONBLOCK);
    printf("touch open fd=%d errno=%d\n", g_tfd, errno);
    /* 独占触摸屏：launcher 收不到触摸，就不会在 xzui 底下点开应用、切 Home 场景、播屏保 SWF
       （实测不 grab 时 launcher 屏保 sleep.swf 会整个盖屏）。HOME 由 xzui 处理：唤醒小智并让屏。
       小智对话期间会临时解除独占（见"让屏"一节），对话结束再重新独占。 */
    touch_grab(1);
    g_wakeup_fd = open(TOUCH_DEV, O_WRONLY | O_NONBLOCK);   /* 只写：定时喂活防屏保 */
    printf("wakeup open fd=%d errno=%d\n", g_wakeup_fd, errno);
    g_kfd = open("/dev/input/event0", O_RDONLY | O_NONBLOCK);
    printf("key open fd=%d errno=%d\n", g_kfd, errno);
    FILE *lf = fopen(LOG_PATH, "rb");
    if (lf) { fseek(lf, 0, SEEK_END); g_log_off = ftell(lf); fclose(lf); }

    if (ha_start_worker()) printf("ha worker start failed\n");
    /* 读取配置后确定有哪些页面：智能家居总在第一页，设置总在最后一页；中间两页只在配置了地址时才有 */
    prefs_load();
    {   /* Wi-Fi 的命令都在这个后台线程里发 */
        pthread_t tid;
        if (pthread_create(&tid, NULL, wf_worker, NULL) == 0) pthread_detach(tid);
        else printf("wifi worker start failed\n");
    }
    /* 大音量模式和呼吸灯的状态原厂不保存，按设置文件里的记录恢复 */
    if (g_loud) { int v = 1; if (svc_call("msg_server", 0x458, 0, &v, 4, NULL, 0) != 0) printf("loud mode: restore failed\n"); }
    if (g_led) { int v = 1; if (svc_call("mqtt_custom_server", 0x2cec, 0, &v, 4, NULL, 0) != 0) printf("led: restore failed\n"); }
    g_act_ms = now_ms();
    g_npages = 1;
    if (xz_conf(XC_FN_HOST)[0]) g_pk[g_npages++] = PK_FN;
    if (xz_conf(XC_PC_HOST)[0]) g_pk[g_npages++] = PK_PC;
    g_pk[g_npages++] = PK_SET;
    if (g_stub) g_pk[g_npages++] = PK_DLG;      /* 对话页只在替身模式下才有，放在最后一页 */
    printf("config: %d page(s), ha=%s\n", g_npages, xz_conf(XC_HA_HOST)[0] ? "set" : "not set");
    {   /* 电脑信息后台线程：独立拉取，避免主线程被 HTTP 阻塞卡 UI */
        pthread_t tid;
        if (page_of(PK_PC) >= 0 && pthread_create(&tid, NULL, pc_worker, NULL) == 0) { pthread_detach(tid); printf("pc worker ok\n"); }
    }
    {   /* 飞牛信息后台线程 */
        pthread_t tid;
        if (page_of(PK_FN) >= 0 && pthread_create(&tid, NULL, fn_worker, NULL) == 0) { pthread_detach(tid); printf("fn worker ok\n"); }
    }
    /* 最多等 4 秒让后台线程拿到第一份设备表，免得页面刚搭好又重建 */
    for (int i = 0; i < 40 && !ha_online() && xz_conf(XC_HA_HOST)[0]; i++) {
        uint32_t t0 = now_ms();
        lv_tick_inc(100);
        lv_timer_handler();
        poll_log();
        uint32_t dt = now_ms() - t0;
        usleep(dt < 100 ? (100 - dt) * 1000 : 1000);
    }
    ha_sync();
    printf("xzlv running: %d devices, page=%d\n", g_n, g_page);
    if (getenv("XZ_DEBUG")) { lv_obj_update_layout(g_scr); dump_layout(); }
    if (getenv("XZ_PAGE")) {          /* 调试：直接停到某一页（从 0 开始） */
        int p0 = atoi(getenv("XZ_PAGE"));
        if (p0 >= 0 && p0 < g_npages) lv_obj_set_tile_id(g_tv, p0, 0, LV_ANIM_OFF);
    }
    if (getenv("XZ_PANEL")) {         /* 调试：直接打开某个设备的控制面板（只显示，不发控制命令）。
                                         要放在切页之后：切页会收起面板 */
        panel_open(atoi(getenv("XZ_PANEL")));
    }
    if (getenv("XZ_FND")) {            /* 调试：直接打开飞牛信息页的某一张详情卡（0=CPU 1=内存 2=存储 3=网络） */
        int fp = page_of(PK_FN);
        if (fp >= 0 && g_page != fp) lv_obj_set_tile_id(g_tv, fp, 0, LV_ANIM_OFF);
        fn_detail_show(atoi(getenv("XZ_FND")));
    }
    if (getenv("XZ_KEY")) lv_timer_create(dbg_key_timer, 3000, NULL);   /* 调试：3 秒后模拟按一次键 */
    if (getenv("XZ_STOCK")) lv_timer_create(dbg_stock_timer, 3000, NULL);   /* 调试：打开原厂设置 */
    if (getenv("XZ_SCRNOW")) lv_timer_create(dbg_scr_timer, 1000, NULL);     /* 调试：息屏 */
    if (getenv("XZ_SHEET")) lv_timer_create(dbg_sheet_timer, 3000, NULL);    /* 调试：打开设置页的二级界面 */

    uint32_t last_tick = now_ms(), last_log = 0, last_report = last_tick;
    for (;;) {
        uint32_t now = now_ms();
        lv_tick_inc(now - last_tick);
        last_tick = now;

        touch_poll();
        uint32_t t0 = now_ms();
        uint32_t wait = lv_timer_handler();
        uint32_t dt = now_ms() - t0;
        if (g_perf_on && dt > g_perf_handler_ms_max) g_perf_handler_ms_max = dt;

        /* 小智一被唤醒，launcher 立刻开始画对话界面，所以要盯紧日志、尽快让屏。
           替身模式下不需要这么急（对话状态由 poll_state 每 100 毫秒读状态文件），日志每 100 毫秒看一次就够 */
        if (now - last_log > (g_stub ? 100u : 10u)) { last_log = now; poll_log(); poll_state(); }

        if (g_perf_on && now - last_report > 5000) {
            printf("perf: blits=%lu px=%lu blit_max=%lums handler_max=%lums fast=%lu\n",
                   (unsigned long)g_perf_blits, (unsigned long)g_perf_px,
                   (unsigned long)g_perf_blit_ms_max, (unsigned long)g_perf_handler_ms_max,
                   (unsigned long)g_fast_blits);
            g_perf_blits = g_perf_px = g_perf_blit_ms_max = g_perf_handler_ms_max = 0;
            last_report = now;
        }

        /* 没有马上要触发的定时器才睡，否则让出 CPU 给下一帧 */
        if (wait == LV_NO_TIMER_READY || wait > 3) usleep(10000);
    }
    return 0;
}
