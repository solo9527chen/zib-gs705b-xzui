/*
 * touchtest.c - 触摸读取 + 坐标绘制测试
 * 读 /dev/input/event2 (GT9xx)，打印坐标范围，并在 fb0 上画点跟随
 * 交叉编译: arm-linux-gnueabihf-gcc -static -O2 -o touchtest touchtest.c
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

    /* 读 ABS 范围 */
    struct input_absinfo absx, absy;
    int minx = 0, maxx = 0, miny = 0, maxy = 0;
    if (ioctl(fd, EVIOCGABS(ABS_X), &absx) == 0) { minx = absx.minimum; maxx = absx.maximum; }
    if (ioctl(fd, EVIOCGABS(ABS_Y), &absy) == 0) { miny = absy.minimum; maxy = absy.maximum; }
    printf("touch range: X[%d..%d] Y[%d..%d]\n", minx, maxx, miny, maxy);
    printf("fb: %dx%d\n", fw, fh);

    /* 清屏黑 */
    int x, y;
    for (y = 0; y < fh; y++) {
        unsigned short *row = (unsigned short *)(fb + (size_t)y * finfo.line_length);
        for (x = 0; x < fw; x++) row[x] = C_BLACK;
    }

    int tx = -1, ty = -1, touching = 0;
    struct input_event ev;
    printf("touch me... (10s)\n");
    time_t start = time(NULL);

    while (time(NULL) - start < 15) {
        if (read(fd, &ev, sizeof(ev)) == sizeof(ev)) {
            if (ev.type == EV_ABS && ev.code == ABS_X) tx = ev.value;
            else if (ev.type == EV_ABS && ev.code == ABS_Y) ty = ev.value;
            else if (ev.type == EV_KEY && ev.code == BTN_TOUCH) touching = ev.value;
            if (tx >= 0 && ty >= 0 && touching) {
                printf("touch %d,%d (down=%d)\n", tx, ty, touching);
                fflush(stdout);
                /* 映射到 fb：横屏 (maxx,maxy) -> 竖屏 (480,800)
                   横 x(0..maxx) -> fb y；横 y(0..maxy) -> fb x */
                int fx, fy;
                if (maxx > 0 && maxy > 0) {
                    fy = (tx - minx) * (fh - 1) / (maxx - minx);
                    fx = (ty - miny) * (fw - 1) / (maxy - miny);
                } else { fx = tx; fy = ty; }
                /* 画 20px 白点 */
                int dx, dy;
                for (dy = -10; dy <= 10; dy++)
                    for (dx = -10; dx <= 10; dx++) {
                        int px = fx + dx, py = fy + dy;
                        if (px < 0 || px >= fw || py < 0 || py >= fh) continue;
                        unsigned short *p = (unsigned short *)(fb + (size_t)py * finfo.line_length + px * 2);
                        *p = (dx*dx + dy*dy <= 100) ? C_WHITE : C_BLACK;
                    }
            }
        }
    }
    printf("touchtest done\n");
    munmap(fb, (size_t)finfo.line_length * vinfo.yres_virtual);
    close(fd); close(fbfd);
    return 0;
}
