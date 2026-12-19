/* xzlaunch.c - 测试工具：给 manager 发"启动应用模块"的消息（type=0x20）。
 *
 * 用法: xzlaunch <模块名>      例如 xzlaunch wiki
 *
 * 消息格式来自对 libapplib.so::send_async_msg 的静态分析：
 *   - 传输是 POSIX 消息队列，目标 manager 的队列叫 /manager_mq（由 manager 启动时创建）。
 *   - 一条消息 0x450 字节：开头 0x48 字节全零，后面是 0x408 字节的消息体
 *       { u32 type; u8 data[0x400]; u32 src_pid; }
 *     type=0x20 表示"启动应用模块"，data 开头是模块的命令行（模块名，可带参数）。
 *   - 队列以 O_WRONLY|O_NONBLOCK 打开，优先级 0。
 * 这里不经过 libapplib：那个库要求调用者先 applib_init 并注册，否则可能触发 manager 的软看门狗。
 */
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
#include <mqueue.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static uint64_t now_ms_local(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

#define MQ_NAME   "/manager_mq"
#define MQ_MSGLEN 0x450
#define MSG_TYPE  0x20

int xz_mq_send(const char *dest, uint32_t type, const char *text);
/* 发送"启动模块"请求。成功返回 0，失败返回 -1（errno 保留）。 */
int xzmod_request(const char *name)
{
    return xz_mq_send("manager", MSG_TYPE, name);
}

/* 往 /<dest>_mq 发一条消息：type 是消息类型，text 是消息体里 data 开头的字符串（没有就传 NULL）。 */
int xz_mq_send(const char *dest, uint32_t type, const char *text)
{
    char qname[64];
    unsigned char buf[MQ_MSGLEN];
    uint32_t pid = (uint32_t)getpid();
    memset(buf, 0, sizeof(buf));
    memcpy(buf + 0x48, &type, 4);
    if (text) snprintf((char *)buf + 0x4c, 0x400, "%s", text);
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

#ifdef XZLAUNCH_MAIN
static void sleep_ms(int ms)
{
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

/* 占位模块 videochat 是否还在 launcher 进程里 */
static int placeholder_loaded(void)
{
    DIR *d = opendir("/proc");
    struct dirent *e;
    int found = 0;
    char p[64], ln[256];
    while (!found && d && (e = readdir(d)) != NULL) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        snprintf(p, sizeof(p), "/proc/%s/comm", e->d_name);
        FILE *f = fopen(p, "r");
        if (!f) continue;
        int ok = fgets(ln, sizeof(ln), f) != NULL && !strcmp(ln, "launcher\n");
        fclose(f);
        if (!ok) continue;
        snprintf(p, sizeof(p), "/proc/%s/maps", e->d_name);
        f = fopen(p, "r");
        if (!f) continue;
        while (!found && fgets(ln, sizeof(ln), f)) found = strstr(ln, "/videochat.so") != NULL;
        fclose(f);
    }
    if (d) closedir(d);
    return found;
}

/* xzlaunch seq <t1> <t2>：做对话动画的时序实验。
 * 先等 t1 毫秒，让占位模块退出（直接给 launcher 发 MSG_APP_QUIT），等它真的退出后再等 t2 毫秒，
 * 然后请求启动原厂对话动画 "wiki SAY_HI"。调用方在这之前先唤醒小智。
 * xzlaunch seq2 <t>：占位模块不动，等 t 毫秒后直接请求启动 "wiki SAY_HI"。 */
static int do_seq(int t1, int t2)
{
    uint64_t t0 = now_ms_local();
    int notify = t1 >= 1000;             /* t1 加 1000 表示请求之后再直接通知 launcher（type 0x27） */
    t1 %= 1000;
    sleep_ms(t1);
    if (t1 >= 0) {
        if (xz_mq_send("launcher", 1, "videochat") != 0) { perror("quit placeholder"); return 1; }
        while (placeholder_loaded() && now_ms_local() - t0 < 2000) sleep_ms(5);
        printf("placeholder gone at %llums\n", (unsigned long long)(now_ms_local() - t0));
    }
    sleep_ms(t2);
    if (xz_mq_send("manager", MSG_TYPE, "wiki SAY_HI") != 0) { perror("launch wiki"); return 1; }
    printf("animation requested at %llums\n", (unsigned long long)(now_ms_local() - t0));
    if (notify) {                        /* 请求之后再直接通知 launcher（type 0x27） */
        sleep_ms(20);
        if (xz_mq_send("launcher", 0x27, NULL) != 0) { perror("notify launcher"); return 1; }
        printf("launcher notified at %llums\n", (unsigned long long)(now_ms_local() - t0));
    }
    return 0;
}

int main(int argc, char **argv)
{
    /* xzlaunch launch <模块名>            请求启动模块（发给 manager）
       xzlaunch raw <目标> <type> [文本]   发任意消息给某个进程的队列，调试用
       xzlaunch seq <t1> <t2>              对话动画时序实验（见 do_seq）
       xzlaunch seq2 <t>                   占位模块不动，t 毫秒后请求对话动画 */
    int r;
    if (argc >= 3 && !strcmp(argv[1], "launch")) {
        r = xzmod_request(argv[2]);
    } else if (argc >= 4 && !strcmp(argv[1], "raw")) {
        r = xz_mq_send(argv[2], (uint32_t)strtoul(argv[3], NULL, 0), argc > 4 ? argv[4] : NULL);
    } else if (argc >= 4 && !strcmp(argv[1], "seq")) {
        return do_seq(atoi(argv[2]), atoi(argv[3]));
    } else if (argc >= 3 && !strcmp(argv[1], "seq2")) {
        return do_seq(-1, atoi(argv[2]));
    } else {
        fprintf(stderr, "usage: %s launch <module> | raw <dest> <type> [text]\n", argv[0]);
        return 2;
    }
    if (r != 0) { perror("xzlaunch"); return 1; }
    printf("ok\n");
    return 0;
}
#endif
