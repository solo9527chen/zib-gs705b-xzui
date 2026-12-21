/* xzstub.c - 顶替原厂桌面（launcher）的替身程序。
 *
 * 作用：原厂的主控程序 manager 要求 launcher 这个进程一直存在，launcher 被信号杀死时它会重启整台设备。
 * 这个程序用极少的代码顶替原厂 launcher：向原厂的程序框架注册为 launcher，然后一直取消息、分发消息。
 * 它不画任何界面，屏幕完全由 xzui 负责。两个进程分开，xzui 出问题时只需要重新启动 xzui。
 *
 * 另外做两件事：
 *   1. 把小智发给桌面的消息转交给 xzui（回复文字、会话结束、表情、唤醒），xzui 用它们绘制对话界面。
 *   2. 作为 launcher 运行时，开屏一次（只往帧缓存写数据，屏幕不会更新，要先调用原厂的开屏命令）。
 *
 * 需要用 uClibc 工具链编译并链接原厂库（编译命令见项目里的 tools\build_uclibc.py）。
 * 转交给 xzui 的消息格式：每条消息第一个字符是类型，后面是内容。
 *   T + 文字   小智的一句回复        A + 名字   要播放的动画名
 *   C          清除回复文字          M + 编号   表情
 *   W + 编号   小智被唤醒            S          一次对话结束 */
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <mqueue.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include "applib_api.h"

extern int applib_register_app(const char *appname);
extern int applib_unregister_app(const char *appname);

#define STUB_VERSION "0.1"
#define XZSTUB_LOG     "/var/upgrade/xzstub.log"
#define XZUI_MQ        "/xzui_mq"        /* 转交给 xzui 的消息队列 */
#define XZUI_MQ_SIZE   1200              /* 每条消息的最大长度 */
#define LCD_ENABLE_IOC 0x4611            /* 原厂的开屏命令，参数 0 表示开屏 */

/* 小智（sair）发给桌面的消息编号，取自上游源码 xiaozhi_config.h */
#define MSG_SUBTITLE     0x233           /* 后面跟 5 和一段文字是回复文字；跟 7 和一个名字是要播放的动画 */
#define MSG_SUB_END      0x231           /* 清除回复文字（一次回复结束） */
#define MSG_SAIR_AWAKE   0x235           /* 小智被唤醒 */
#define MSG_SAIR_EMOTION 0x236           /* 表情，后面跟一个表情编号 */
#define MSG_SAIR_END     0x238           /* 一次对话结束 */

static mqd_t g_xzui_mq = (mqd_t)-1;

static void on_term(int sig)
{
    (void)sig;
    /* 直接以退出码 0 结束。不能只设置标志再等循环退出：取消息的函数会一直等到有消息为止，
       结束信号到来后进程可能很久都不退出 */
    _exit(0);
}

/* 日志每次启动时清空；运行中超过 16KB 就不再写入，不会占满 /var/upgrade */
static void logmsg(const char *fmt, ...)
{
    static int off;
    struct stat st;
    if (off || (stat(XZSTUB_LOG, &st) == 0 && st.st_size > 16384)) { off = 1; return; }
    int fd = open(XZSTUB_LOG, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) return;
    char line[360];
    time_t t = time(NULL);
    struct tm tmv;
    localtime_r(&t, &tmv);
    int n = snprintf(line, sizeof(line), "[%02d:%02d:%02d] ", tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    va_list ap;
    va_start(ap, fmt);
    int m = vsnprintf(line + n, sizeof(line) - n - 2, fmt, ap);
    va_end(ap);
    if (m < 0) m = 0;
    n += m;
    if (n > (int)sizeof(line) - 2) n = (int)sizeof(line) - 2;
    line[n++] = '\n';
    (void)!write(fd, line, (size_t)n);
    close(fd);
}

/* 发给 xzui。xzui 没有运行或者队列满了时，这条消息就丢弃 */
static void xzui_send(const char *s)
{
    if (g_xzui_mq != (mqd_t)-1) (void)mq_send(g_xzui_mq, s, strlen(s), 0);
}

/* 处理收到的一条消息。buf 的开头是消息编号，接着是这条消息自己的内容 */
static void handle_msg(const unsigned char *buf, int cap)
{
    int type = 0, sub = 0;
    char out[XZUI_MQ_SIZE];
    if (cap < 8) return;
    memcpy(&type, buf, 4);
    memcpy(&sub, buf + 4, 4);
    switch (type) {
    case MSG_SUBTITLE:
        if (sub == 5 || sub == 7) {
            const char *text = (const char *)buf + 8;
            int len = (int)strnlen(text, (size_t)(cap - 8));
            if (len > (int)sizeof(out) - 2) len = (int)sizeof(out) - 2;
            if (len == 0 && sub == 5) { xzui_send("C"); return; }   /* 空文字：清除回复文字 */
            out[0] = (sub == 5) ? 'T' : 'A';
            memcpy(out + 1, text, (size_t)len);
            out[1 + len] = '\0';
            xzui_send(out);
            logmsg("subtitle %s len=%d", sub == 5 ? "text" : "anim", len);
        }
        break;
    case MSG_SUB_END:
        xzui_send("C");
        logmsg("subtitle end");
        break;
    case MSG_SAIR_EMOTION:
        snprintf(out, sizeof(out), "M%d", sub);
        xzui_send(out);
        logmsg("emotion %d", sub);
        break;
    case MSG_SAIR_AWAKE:
        snprintf(out, sizeof(out), "W%d", sub);
        xzui_send(out);
        logmsg("awake %d", sub);
        break;
    case MSG_SAIR_END:
        xzui_send("S");
        logmsg("session end");
        break;
    default:
        break;
    }
}

/* 开屏一次。之后由 xzui 往帧缓存里画界面 */
static void lcd_enable(void)
{
    int fd = open("/dev/fb0", O_RDWR);
    if (fd < 0) { logmsg("fb open failed errno=%d", errno); return; }
    int r = ioctl(fd, LCD_ENABLE_IOC, 0);
    logmsg("lcd enable ioctl=%d errno=%d", r, errno);
    close(fd);
}

int main(int argc, char **argv)
{
    const char *argv0 = argc > 0 && argv[0] ? argv[0] : "";
    int as_launcher = strcmp(basename((char *)argv0), "launcher") == 0;
    const char *name = getenv("XZSTUB_NAME");
    if (!name || !name[0]) name = as_launcher ? "launcher" : "xzstub";

    signal(SIGTERM, on_term);
    signal(SIGINT, on_term);
    signal(SIGHUP, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);

    {   /* 日志每次启动时清空 */
        int fd = open(XZSTUB_LOG, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) close(fd);
    }
    logmsg("xzstub " STUB_VERSION " start pid=%d name=%s argv0=%s", (int)getpid(), name, argv0);

    /* 消息队列要用到 /dev/mqueue 文件系统 */
    mkdir("/dev/mqueue", 0755);
    (void)mount("none", "/dev/mqueue", "mqueue", 0, NULL);

    if (as_launcher) lcd_enable();

    {
        struct mq_attr attr;
        memset(&attr, 0, sizeof(attr));
        attr.mq_maxmsg = 32;
        attr.mq_msgsize = XZUI_MQ_SIZE;
        g_xzui_mq = mq_open(XZUI_MQ, O_WRONLY | O_CREAT | O_NONBLOCK, 0666, &attr);
        logmsg("xzui mq=%d errno=%d", (int)g_xzui_mq, errno);
    }

    (void)applib_unregister_app(name);      /* 上一次没有正常退出时会留下登记，先清掉 */
    int reg = applib_register_app(name);
    logmsg("register_app(%s)=%d errno=%d", name, reg, errno);
    int ret = applib_init(argc, argv);
    logmsg("applib_init=%d errno=%d", ret, errno);
    /* 结束信号的处理要在 applib_init 之后再设置一次：原厂框架初始化时会装上它自己的处理函数 */
    signal(SIGTERM, on_term);
    signal(SIGINT, on_term);
    if (!ret) {                             /* 注册失败时也不能退出（退出会导致设备重启），原地常驻 */
        logmsg("applib_init failed, staying alive");
        for (;;) sleep(1);
    }

    /* get_msg 的返回值是 1 表示收到消息（不是长度），内容从缓冲区开头算起共 1032 字节 */
    unsigned char buf[MSG_SIZE];
    for (;;) {
        int n = get_msg(buf);
        if (n > 0) {
            handle_msg(buf, MSG_SIZE - 0x48);
            dispatch_msg(buf);              /* 交给原厂框架处理系统消息（包括喂软看门狗） */
        } else {
            usleep(100000);
        }
    }
}
