/* fbmon.c - 设备端诊断：按时间记录"屏幕正在显示的缓冲里是不是 xzui 的画面"。
 *
 * 背景：launcher 每 500ms 翻一次页。翻页后显示缓冲里先是原厂桌面，xzui 的补帧线程再把它盖回去。
 * 原厂画面露出的时间到底有多长，眼睛没法量，用这个工具在设备上高频采样：
 *   - ioctl 读当前 yoffset（哪个缓冲在显示）
 *   - 在两个缓冲里各取几段"哨兵像素"（xzui 画面的底色处），和开机时记下的参考值比较
 * 每当 yoffset 或"是不是 xzui 画面"发生变化，就打印一行：相对上一事件过了多少微秒。
 *
 * 用法: fbmon [秒数，默认 5] [界面 y 坐标，默认 126（卡片之间的空隙，xzui 这里是底色）]
 */
#include <fcntl.h>
#include <linux/fb.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sched.h>
#include <sys/time.h>
#include <unistd.h>

#define SCR_H 480
#define NX 3            /* 取 3 个竖条 */
#define NS 8            /* 每条 8 个像素 */
static const int SX[NX] = { 8, 400, 792 };

static uint64_t now_us(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000000u + (uint64_t)tv.tv_usec;
}

/* 缓冲 buf 里第 x 条哨兵段是不是全是参考色 */
static int strip_ok(const uint8_t *fb, int buf, int line, int yres, int x, int y0, uint16_t ref)
{
    const uint16_t *p = (const uint16_t *)(fb + (size_t)buf * yres * line + (size_t)x * line);
    for (int i = 0; i < NS; i++) if (p[SCR_H - 1 - y0 - i] != ref) return 0;
    return 1;
}

int main(int argc, char **argv)
{
    double secs = argc > 1 ? atof(argv[1]) : 5.0;
    int y0 = argc > 2 ? atoi(argv[2]) : 126;
    int fd = open("/dev/fb0", O_RDONLY);
    if (fd < 0) { perror("open fb0"); return 1; }
    struct fb_fix_screeninfo fi;
    struct fb_var_screeninfo vi;
    if (ioctl(fd, FBIOGET_FSCREENINFO, &fi) || ioctl(fd, FBIOGET_VSCREENINFO, &vi)) { perror("ioctl"); return 1; }
    int line = (int)fi.line_length, yres = (int)vi.yres;
    uint8_t *fb = mmap(0, (size_t)line * vi.yres_virtual, PROT_READ, MAP_SHARED, fd, 0);
    if (fb == MAP_FAILED) { perror("mmap"); return 1; }

    /* 参考色：等画面稳住（连续 200ms 三个竖条都是同一种颜色）后，取显示缓冲里第一条哨兵段的颜色 */
    uint16_t ref = 0;
    for (;;) {
        int stable = 1;
        uint64_t t0 = now_us();
        uint16_t c = *(const uint16_t *)(fb + (size_t)vi.yoffset * line + (size_t)SX[0] * line + (SCR_H - 1 - y0) * 2);
        while (now_us() - t0 < 200000) {
            ioctl(fd, FBIOGET_VSCREENINFO, &vi);
            uint16_t d = *(const uint16_t *)(fb + (size_t)vi.yoffset * line + (size_t)SX[0] * line + (SCR_H - 1 - y0) * 2);
            if (d != c) { stable = 0; break; }
        }
        if (stable) { ref = c; break; }
    }
    printf("ref color=0x%04x line=%d yres=%d start yoffset=%d\n", ref, line, yres, vi.yoffset);

    uint64_t t_start = now_us(), t_ev = t_start, n_iter = 0;
    unsigned last_y = 0xFFFFFFFF;
    int last_f = -1, last_b = -1;
    long n_front_bad = 0, front_bad_us = 0, front_bad_max = 0;
    uint64_t bad_since = 0;
    while (now_us() - t_start < (uint64_t)(secs * 1000000.0)) {
        ioctl(fd, FBIOGET_VSCREENINFO, &vi);
        unsigned y = vi.yoffset;
        int cur = (int)(y / (unsigned)yres);
        int f = strip_ok(fb, cur, line, yres, SX[1], y0, ref) && strip_ok(fb, cur, line, yres, SX[0], y0, ref)
                && strip_ok(fb, cur, line, yres, SX[2], y0, ref);
        int b = strip_ok(fb, 1 - cur, line, yres, SX[1], y0, ref) && strip_ok(fb, 1 - cur, line, yres, SX[2], y0, ref);
        uint64_t t = now_us();
        if (last_f == 0 && f != 0) {
            long d = (long)(t - bad_since);
            n_front_bad++; front_bad_us += d; if (d > front_bad_max) front_bad_max = d;
        }
        if (f == 0 && last_f != 0) bad_since = t;
        if ((int)y != (int)last_y || f != last_f || b != last_b) {
            uint16_t v[3];
            for (int k = 0; k < NX; k++)
                v[k] = *(const uint16_t *)(fb + (size_t)cur * yres * line + (size_t)SX[k] * line + (SCR_H - 1 - y0) * 2);
            printf("+%8.3fms yoff=%u front=%s back=%s  (显示缓冲三条哨兵的首像素: 左=%04x 中=%04x 右=%04x)\n",
                   (t - t_ev) / 1000.0, y, f ? "xzui" : "STOCK", b ? "xzui" : "stock", v[0], v[1], v[2]);
            t_ev = t; last_y = y; last_f = f; last_b = b;
        }
        if ((n_iter & 15) == 0) sched_yield();      /* 别把 CPU 占满，只捡空闲时间采样 */
        n_iter++;
    }
    printf("done: samples=%lu  front-not-xzui events=%ld avg=%.2fms max=%.2fms\n", (unsigned long)n_iter,
           n_front_bad, n_front_bad ? front_bad_us / 1000.0 / n_front_bad : 0.0, front_bad_max / 1000.0);
    return 0;
}
