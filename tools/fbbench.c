/* fbbench.c - 设备端诊断：量帧缓存（不经 CPU 缓存的映射）各种写法的速度。
 * 每次写的是"当前没在显示的那个缓冲"，写完再把原来的内容拷回去，屏幕上不会看到。
 * 用法: fbbench [每种写法的重复次数，默认 5] */
#include <arm_neon.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/time.h>

static uint64_t now_us(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000000u + (uint64_t)tv.tv_usec;
}

static const uint8_t *g_back;
static int g_line;
static const uint16_t *g_snap;      /* 快照：800 行 x 480 像素，界面横向排列的画面转成帧缓存方向 */

/* 按行拷：快照 -> 帧缓存，左右两头往中间交替（和 xzui 的 snap_show 一样的顺序） */
static double bench_rows(int reps, int variant)
{
    uint64_t t = now_us();
    for (int r = 0; r < reps; r++) {
        for (int xl = 0, xr = 799; xl <= xr; xl++, xr--) {
            if (variant >= 2) {          /* 带预取的写法：提前 6 行把数据读进缓存 */
                for (int k = 1; k <= 6; k++) {
                    if (xl + k <= 799) for (int c = 0; c < 480; c += 32) __builtin_prefetch(g_snap + (size_t)(xl + k) * 480 + c);
                    if (xr - k > xl + k - 1) for (int c = 0; c < 480; c += 32) __builtin_prefetch(g_snap + (size_t)(xr - k) * 480 + c);
                }
            }
            for (int pass = 0; pass < 2; pass++) {
                int x = pass ? xr : xl;
                const uint16_t *s = g_snap + (size_t)x * 480;
                uint16_t *d = (uint16_t *)(g_back + (size_t)x * g_line);
                if (variant == 0 || variant == 2) {
                    for (int i = 0; i < 120; i++) ((uint64_t *)d)[i] = ((const uint64_t *)s)[i];
                } else if (variant == 1 || variant == 3) {
                    memcpy(d, s, 960);
                } else if (variant == 4) {
                    for (int i = 0; i < 60; i++) vst1q_u16(d + i * 8, vld1q_u16(s + i * 8));
                } else {
                    for (int i = 0; i < 30; i++) {
                        vst1q_u16(d + i * 16, vld1q_u16(s + i * 16));
                        vst1q_u16(d + i * 16 + 8, vld1q_u16(s + i * 16 + 8));
                    }
                }
                if (xl == xr) break;
            }
        }
    }
    return (now_us() - t) / 1000.0 / reps;
}

int main(int argc, char **argv)
{
    int reps = argc > 1 ? atoi(argv[1]) : 5;
    int fd = open("/dev/fb0", O_RDWR);
    struct fb_fix_screeninfo fi;
    struct fb_var_screeninfo vi;
    if (ioctl(fd, FBIOGET_FSCREENINFO, &fi) || ioctl(fd, FBIOGET_VSCREENINFO, &vi)) { perror("ioctl"); return 1; }
    size_t buf = (size_t)fi.line_length * vi.yres;
    uint8_t *fb = mmap(0, buf * 2, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (fb == MAP_FAILED) { perror("mmap"); return 1; }
    uint8_t *back = fb + (vi.yoffset ? 0 : buf);          /* 没在显示的那个缓冲 */
    uint16_t *save = malloc(buf);
    memcpy(save, back, buf);
    g_back = back;
    g_line = (int)fi.line_length;
    g_snap = malloc(buf);
    for (size_t i = 0; i < buf / 2; i++) ((uint16_t *)g_snap)[i] = (uint16_t)(i * 7);

    size_t n = buf / 2, m8 = buf / 16;
    uint16_t *p = (uint16_t *)back;
    uint64_t *q = (uint64_t *)back;
    uint16x8_t v16 = vdupq_n_u16(0x2222);
    uint64_t t = now_us();
    for (int r = 0; r < reps; r++) for (size_t i = 0; i < n; i++) p[i] = (uint16_t)(i * 7 + r);
    printf("整屏 16-bit 写       : %.2f ms\n", (now_us() - t) / 1000.0 / reps);
    t = now_us();
    for (int r = 0; r < reps; r++) for (size_t i = 0; i < n / 4; i++) q[i] = 0x1111111111111111ULL * (uint64_t)(i + r);
    printf("整屏 64-bit 写       : %.2f ms\n", (now_us() - t) / 1000.0 / reps);
    t = now_us();
    for (int r = 0; r < reps; r++) for (size_t i = 0; i < m8; i++) vst1q_u16((uint16_t *)back + i * 8, v16);
    printf("整屏 NEON 16 字节写  : %.2f ms\n", (now_us() - t) / 1000.0 / reps);

    printf("按行拷 快照->帧缓存（两头往中间）:\n");
    printf("  64-bit 不预取      : %.2f ms\n", bench_rows(reps, 0));
    printf("  memcpy 不预取      : %.2f ms\n", bench_rows(reps, 1));
    printf("  64-bit + 预取      : %.2f ms\n", bench_rows(reps, 2));
    printf("  memcpy + 预取      : %.2f ms\n", bench_rows(reps, 3));
    printf("  NEON 16 字节 + 预取: %.2f ms\n", bench_rows(reps, 4));
    printf("  NEON 32 字节 + 预取: %.2f ms\n", bench_rows(reps, 5));

    memcpy(back, save, buf);      /* 把后台缓冲恢复成原来的样子 */
    free(save);
    free((void *)g_snap);
    return 0;
}
