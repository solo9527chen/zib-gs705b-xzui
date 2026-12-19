/*
 * touchmap.c - 触摸坐标映射验证
 * 读 GT5688 MT 协议坐标，在 fb0 上画点跟随手指
 * 打印原始坐标 + 映射坐标，用于确认旋转/翻转关系
 * 交叉编译: arm-linux-gnueabihf-gcc -static -O2 -o touchmap touchmap.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <linux/fb.h>
#include <linux/input.h>

#define C_WHITE 0xFFFF
#define C_RED   0xF800
#define C_GREEN 0x07E0
#define C_BLACK 0x0000

int main(void)
{
    int fbfd = open("/dev/fb0", O_RDWR);
    if (fbfd < 0) { perror("open fb0"); return 1; }
    struct fb_var_screeninfo vinfo;
    struct fb_fix_screeninfo finfo;
    ioctl(fbfd, FBIOGET_VSCREENINFO, &vinfo);
    ioctl(fbfd, FBIOGET_FSCREENINFO, &finfo);
    int fw = vinfo.xres, fh = vinfo.yres;
    unsigned char *fb = mmap(0, (size_t)finfo.line_length * vinfo.yres_virtual,
                             PROT_READ | PROT_WRITE, MAP_SHARED, fbfd, 0);
    if (fb == MAP_FAILED) { perror("mmap"); return 1; }

    int fd = open("/dev/input/event2", O_RDONLY);
    if (fd < 0) { perror("open event2"); return 1; }

    /* 读 MT 坐标范围 */
    struct input_absinfo ax, ay;
    int tmaxx = 800, tmaxy = 480;
    if (ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &ax) == 0) tmaxx = ax.maximum;
    if (ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &ay) == 0) tmaxy = ay.maximum;
    printf("touch range: X[0..%d] Y[0..%d]  fb: %dx%d\n", tmaxx, tmaxy, fw, fh);

    /* 清屏黑 */
    int x, y;
    for (y = 0; y < fh; y++) {
        unsigned short *row = (unsigned short *)(fb + (size_t)y * finfo.line_length);
        for (x = 0; x < fw; x++) row[x] = C_BLACK;
    }

    int tx = -1, ty = -1, tid = -1;
    int last_fx = -1, last_fy = -1;
    struct input_event ev;
    printf("touch and drag... (20s)\n");
    fflush(stdout);
    time_t start = time(NULL);

    while (time(NULL) - start < 20) {
        if (read(fd, &ev, sizeof(ev)) != sizeof(ev)) continue;
        if (ev.type == EV_ABS) {
            if (ev.code == ABS_MT_POSITION_X) tx = ev.value;
            else if (ev.code == ABS_MT_POSITION_Y) ty = ev.value;
            else if (ev.code == ABS_MT_TRACKING_ID) tid = ev.value;
        } else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
            if (tid < 0) {
                /* 抬起：清屏 */
                for (y = 0; y < fh; y++) {
                    unsigned short *row = (unsigned short *)(fb + (size_t)y * finfo.line_length);
                    for (x = 0; x < fw; x++) row[x] = C_BLACK;
                }
                last_fx = last_fy = -1;
            } else if (tx >= 0 && ty >= 0) {
                /* 映射假设2：横屏(tx,ty) -> 竖屏 fb (顺时针旋转)
                   fx = 480 - ty (触摸Y->fb x,反向), fy = tx (触摸X->fb y) */
                int fx = (tmaxy - ty) * fw / (tmaxy ? tmaxy : 480);
                int fy = tx * fh / (tmaxx ? tmaxx : 800);
                if (fx < 0) fx = 0; if (fx >= fw) fx = fw - 1;
                if (fy < 0) fy = 0; if (fy >= fh) fy = fh - 1;
                printf("t=(%d,%d) -> f=(%d,%d)\n", tx, ty, fx, fy);
                fflush(stdout);
                /* 画 12px 白点 */
                int dx, dy;
                for (dy = -12; dy <= 12; dy++)
                    for (dx = -12; dx <= 12; dx++) {
                        int px = fx + dx, py = fy + dy;
                        if (px < 0 || px >= fw || py < 0 || py >= fh) continue;
                        unsigned short *p = (unsigned short *)(fb + (size_t)py * finfo.line_length + px * 2);
                        *p = (dx*dx + dy*dy <= 144) ? C_WHITE : C_BLACK;
                    }
                last_fx = fx; last_fy = fy;
            }
        }
    }
    printf("touchmap done\n");
    munmap(fb, (size_t)finfo.line_length * vinfo.yres_virtual);
    close(fd); close(fbfd);
    return 0;
}
