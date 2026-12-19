/*
 * evdump.c - 通用输入事件转储，摸屏看 goodix-ts 真实上报格式
 */
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <fcntl.h>
#include <unistd.h>
#include <linux/input.h>

int main(int argc, char **argv)
{
    const char *dev = argc > 1 ? argv[1] : "/dev/input/event2";
    int fd = open(dev, O_RDONLY);
    if (fd < 0) { perror("open"); return 1; }
    printf("dumping %s ... (15s, touch the screen)\n", dev);
    fflush(stdout);
    struct input_event ev;
    time_t start = time(NULL);
    while (time(NULL) - start < 15) {
        if (read(fd, &ev, sizeof(ev)) == sizeof(ev)) {
            printf("type=%u code=%u value=%d\n", ev.type, ev.code, ev.value);
            fflush(stdout);
        }
    }
    printf("done\n");
    return 0;
}
