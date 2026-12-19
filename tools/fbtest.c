/*
 * fbtest.c - 最小 framebuffer 直绘测试
 * 验证 ATS3605 设备上绕过 launcher 直接画 /dev/fb0 是否可行
 * 交叉编译: arm-linux-gnueabihf-gcc -static -O2 -o fbtest fbtest.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <linux/fb.h>

/* RGB565 常用颜色 */
#define RGB565(r,g,b) ((((r)&0x1F)<<11)|(((g)&0x3F)<<5)|((b)&0x1F))
#define C_RED    0xF800
#define C_GREEN  0x07E0
#define C_BLUE   0x001F
#define C_WHITE  0xFFFF
#define C_BLACK  0x0000
#define C_YELLOW 0xFFE0
#define C_CYAN   0x07FF
#define C_MAGENTA 0xF81F

int main(void)
{
    int fd = open("/dev/fb0", O_RDWR);
    if (fd < 0) { perror("open /dev/fb0"); return 1; }

    struct fb_var_screeninfo vinfo;
    struct fb_fix_screeninfo finfo;
    if (ioctl(fd, FBIOGET_VSCREENINFO, &vinfo)) { perror("get vinfo"); return 1; }
    if (ioctl(fd, FBIOGET_FSCREENINFO, &finfo)) { perror("get finfo"); return 1; }

    printf("fb: xres=%d yres=%d xvir=%d yvir=%d bpp=%d line=%d\n",
           vinfo.xres, vinfo.yres, vinfo.xres_virtual, vinfo.yres_virtual,
           vinfo.bits_per_pixel, finfo.line_length);

    int bpp = vinfo.bits_per_pixel / 8;
    size_t size = (size_t)finfo.line_length * vinfo.yres_virtual;
    unsigned char *fb = mmap(0, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (fb == MAP_FAILED) { perror("mmap"); return 1; }

    int w = vinfo.xres, h = vinfo.yres;
    int x, y;

    /* 1. 全屏红色 */
    for (y = 0; y < h; y++) {
        unsigned short *row = (unsigned short *)(fb + (size_t)y * finfo.line_length);
        for (x = 0; x < w; x++) row[x] = C_RED;
    }
    sleep(2);

    /* 2. 三色横条纹（验证坐标正确） */
    for (y = 0; y < h; y++) {
        unsigned short c = (y < h/3) ? C_GREEN : (y < h*2/3) ? C_BLUE : C_YELLOW;
        unsigned short *row = (unsigned short *)(fb + (size_t)y * finfo.line_length);
        for (x = 0; x < w; x++) row[x] = c;
    }
    sleep(2);

    /* 3. 中央白色方块 + 四角标记 */
    for (y = 0; y < h; y++) {
        unsigned short *row = (unsigned short *)(fb + (size_t)y * finfo.line_length);
        for (x = 0; x < w; x++) row[x] = C_BLACK;
    }
    for (y = h/2 - 60; y < h/2 + 60; y++) {
        unsigned short *row = (unsigned short *)(fb + (size_t)y * finfo.line_length);
        for (x = w/2 - 60; x < w/2 + 60; x++) row[x] = C_WHITE;
    }
    /* 四角小方块 */
    for (y = 0; y < 20; y++) {
        unsigned short *row = (unsigned short *)(fb + (size_t)y * finfo.line_length);
        for (x = 0; x < 20; x++) row[x] = C_RED;
        row = (unsigned short *)(fb + (size_t)y * finfo.line_length);
        for (x = w - 20; x < w; x++) row[x] = C_GREEN;
    }
    for (y = h - 20; y < h; y++) {
        unsigned short *row = (unsigned short *)(fb + (size_t)y * finfo.line_length);
        for (x = 0; x < 20; x++) row[x] = C_BLUE;
        for (x = w - 20; x < w; x++) row[x] = C_MAGENTA;
    }
    sleep(5);

    munmap(fb, size);
    close(fd);
    printf("fbtest done\n");
    return 0;
}
