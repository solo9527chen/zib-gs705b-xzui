/* xzmod.c - 占住原厂 launcher 的"应用模块"（编译成 xzmod.so）。
 *
 * 作用：原厂 launcher 只有自己的主循环在跑的时候才重画桌面（星空动画，每 500ms 翻一次页）。
 * launcher 运行一个应用模块期间，主循环停在模块的 main 里，桌面不再重画、不再翻页，
 * 帧缓存就完全归 xzui（另一个独立进程，直接写 /dev/fb0）所有——不用再和它抢，也就不会闪。
 *
 * 启动方式（静态分析结论，见 src/re_applib；2026-12-19 设备 .60 实测可用）：xzui 给 manager 发一条
 * type=0x20 的异步消息（走 POSIX 消息队列 /manager_mq，格式见 xzlv.c 的"独立图层"一节），
 * 消息体是模块的命令行（"videochat"）。manager 确认 /usr/lib/<模块名>.so 存在后，
 * 把命令行写进共享配置 APPLIB_NEXT_APP，再通知 launcher；launcher 的 applib_run_module 就会
 * dlopen("<模块名>.so") 并调用它的 main，直到 main 返回。
 * dlopen 用的是相对名，而设备开机时 LD_LIBRARY_PATH 最前面是 /var/upgrade，
 * 所以把本文件编译成的 .so 放成 /var/upgrade/<模块名>.so 就能顶替那个原厂模块，不用改只读分区。
 * 借用的名字是 videochat（一个不会被系统自动启动的原厂应用）。不能借用 wiki：
 * 原厂的语音对话动画就是 "wiki SAY_HI" 这个模块，顶替它会让对话时没有原厂动画。
 *
 * 编译时必须加 -Wl,--hash-style=sysv：设备的动态加载器只认传统哈希表（见 _build_mod.py）。
 *
 * 本模块自己不画任何东西，只做两件事：
 *   1. 不停地取消息、分发消息（get_msg / dispatch_msg）。这一步不能省：取消息时才会刷新本进程的
 *      软看门狗期限，manager 发现 launcher 超过约 50 秒没刷新就会杀掉它或重启设备。
 *   2. 收到 MSG_APP_QUIT（type=1，目标就是本模块）就退出循环，让 launcher 去运行下一个模块
 *      （比如小智对话时原厂的 boot_push 动画）。
 *
 * 这个 main 跑在 launcher 进程里：它一旦崩溃就是 launcher 崩溃，所以这里不放任何多余逻辑，
 * 也不依赖 libc（用 -nostdlib 编译，没有 NEEDED 项；用到的 7 个函数都由 launcher 已加载的库提供）。
 */

typedef unsigned int u32;
typedef unsigned char u8;

/* manager / launcher 之间传递的消息，共 0x408 字节 */
typedef struct {
    u32 type;           /* 1 = MSG_APP_QUIT */
    u8  data[0x400];    /* type=1 时开头是目标模块名 */
    u32 src_pid;
} apl_msg_t;

extern int  applib_init(int argc, char **argv);          /* 成功返回正数 */
extern int  applib_quit(void);                           /* 无参数，返回 1 */
extern void register_sys_dispatcher(void (*fn)(void *m));
extern void unregister_sys_dispatcher(void);
extern int  get_msg(void *msg);                          /* 1 = 取到消息，0 = 消息循环已被要求退出 */
extern void dispatch_msg(void *msg);

static apl_msg_t g_msg;
static int g_running = 1;

/* 收到 MSG_APP_QUIT：只把自己的循环标志清掉，main 随即返回。
 * 不能像原厂模块那样调用 exit_msg_loop()：它设置的"退出消息循环"状态会一直留到下一个模块，
 * 而 launcher 往往直接在本模块返回后接着运行下一个模块（比如对话一开始就切到原厂对话动画
 * wiki SAY_HI），那个模块的 get_msg 会立刻返回 0，于是它刚启动就退出了
 * （2026-12-19 设备 .60 实测：原厂对话动画只播了 300ms 就退出，内核日志里没有它的 _play_tts_timer）。 */
static void on_sys_msg(void *m)
{
    if (((const apl_msg_t *)m)->type == 1) g_running = 0;   /* 目标名已由 get_msg 核对过 */
}

int main(int argc, char **argv)
{
    if (applib_init(argc, argv) <= 0) return 1;
    register_sys_dispatcher(on_sys_msg);
    while (g_running && get_msg(&g_msg)) dispatch_msg(&g_msg);
    unregister_sys_dispatcher();
    applib_quit();
    return 0;
}
