/* Home Assistant 的地址和访问令牌。
   这里是编译进程序里的默认值。程序运行时会先读设备上的 /var/upgrade/xzui.conf，
   文件里写了的项以文件为准（格式见 device/xzui.conf.example），
   所以使用编译好的程序时不需要改这个文件，自己编译时通常也不需要。

   一定要把地址和令牌编译进程序时：复制这个文件为 ha_config.h，填上自己的信息。
   ha_config.h 里含有令牌，不要提交到代码仓库。 */

#define HA_HOST ""           /* Home Assistant 所在机器的 IP 地址；留空表示没有接 */
#define HA_PORT 8123         /* 端口，默认 8123 */
#define HA_TOKEN ""          /* 长期访问令牌：头像 → 安全 → 长期访问令牌 */
