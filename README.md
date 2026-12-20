# 智伴 1X（GS705B）改造：小智语音助手 + 信息面板

![platform](https://img.shields.io/badge/platform-ATS3605%20%2F%20ARMv7-blue)
![os](https://img.shields.io/badge/kernel-Linux%203.10.52-lightgrey)
![status](https://img.shields.io/badge/status-working-success)
![license](https://img.shields.io/badge/license-MIT-green)

**适用机型：智伴 1X 教育机器人（内部型号 GS705B）**

把一台原厂语音服务已经停止运营的旧机器人，改成一台"语音助手 + 信息面板"。**不拆机，不改原厂系统，删掉文件就能恢复原状。**

> 做法不是刷固件。原厂系统所在的分区是只读的，完全没有改动。
> 小智、自制界面和开机脚本都放在设备上一个约 10 MB 的可写分区（`/var/upgrade`）里，删掉这些文件就回到原厂。

我有一台旧的智伴 1X 教育机器人（内部型号 GS705B），它的原厂语音服务已经停止运营，放在家里一直没有用。这个仓库是我对它的改造：我用开源的小智语音助手代替了原来的语音服务，并且为它的屏幕重写了界面。

改造之后，它平时放在我的桌面上，屏幕一直亮着：既能和小智对话，也能在屏幕上直接控制和查看各种东西。我用它控制 Home Assistant 里的设备、查看飞牛 NAS 和 Windows 电脑的状态。界面是我为这块 800×480 的屏幕重新设计的，界面程序叫 xzui。

> **使用有风险。** 操作不当可能让设备无法启动。请先读完本文，再动手。

## 一、适用设备

| 项目 | 值 |
|---|---|
| 机型 | 智伴 1X 教育机器人（内部型号 **GS705B**）。只在这一款机型上验证过 |
| 主控 | Actions ATS3605（也叫 ATM7051），4 核 Cortex-A5，频率 240 到 900 MHz |
| 内存 | 64 MB，其中 Linux 可用约 56 MB |
| 存储 | 128 MB NAND。原厂系统的分区是只读的；可写的 `/var/upgrade` 分区约 10 MB |
| 系统 | Linux 3.10.52（armv7l），uClibc，squashfs 根文件系统 |
| 屏幕 | 800×480 彩色触摸屏 |
| 网络 | RTL8189FS，只支持 2.4G Wi-Fi |

识别方法：机身或包装上的型号是 GS705B；用 USB 线连接电脑时，`adb devices -l` 显示的设备型号也是 GS705B。

## 二、能做到什么

我平时用它做下面这几件事。带"可选"的几项是我自己的环境里的接法，可以选择不接，不接时对应的页面不出现或者提示还没有配置：

| 做什么 | 我的用法 | 状态 |
|---|---|---|
| **和小智对话** | 按顶部的对话键，或者对它说"智伴智伴"，就可以和小智语音助手对话：问问题、聊天，或者用语音控制家里的设备。对话时显示设备自带的原厂对话界面 | 支持。语音唤醒需要设备带有授权文件，见"语音唤醒" |
| **控制智能家居** | 屏幕上显示我 Home Assistant 里的设备，一屏 8 张卡片。点一下设备的卡片，可以直接在屏幕上开关灯、调空调的温度和模式 | 可选，需要接入 Home Assistant |
| **监控飞牛 NAS** | 查看我的飞牛 NAS 的处理器、内存、存储和网络状况，有实时走势图 | 可选，需要在 NAS 上运行一个监控程序 |
| **监控电脑状态** | 查看我的 Windows 电脑的处理器、内存、显卡、磁盘、网络，以及占用处理器最多的进程 | 可选，需要接入 MCP，并在电脑上安装 Argus |
| **调整设备的设置** | 设定息屏时间、屏幕亮度、立即息屏、打开原厂设置 | 支持，设置页在最后一页 |
| **用语音控制设备、查询电脑状态** | 对小智说"把客厅的灯关掉"，或者"看看电脑现在处理器的占用是多少"，它会调用 Home Assistant 和 Argus 的工具 | 可选，通过小智的 MCP 接入点接入 |

上游项目自带的网页控制面板照常可用。目前做不到的有三件事：

- **修改唤醒词**：唤醒模型里固定了"智伴智伴"。
- **使用原厂的"视频聊天"功能**：自制界面借用了它的模块名，见"工作原理"。
- **更换系统或者内核**：没有这个芯片的内核源码，只能使用原厂的内核。

各项数据是怎么接进来的，见"数据是怎么接进来的"。

## 三、效果图

**控制智能家居。** 智能家居页显示 Home Assistant 里的设备，一屏放 8 张卡片。点开一张卡片，可以直接在屏幕上操作：

| 智能家居页 | 点开一台空调后的控制面板 |
|---|---|
| ![智能家居页](docs/images/home.png) | ![设备的控制面板](docs/images/panel.png) |

**监控飞牛 NAS。** 总览页的四张卡片显示处理器、内存、存储和网络的概况。点右上角的"资源详情"进入详情页，左边切换标签，右边是各项数据和实时走势图：

| 飞牛信息总览 | 资源详情：处理器 |
|---|---|
| ![飞牛信息总览](docs/images/fnos.png) | ![资源详情：处理器](docs/images/fnos-cpu.png) |

| 资源详情：内存 | 资源详情：存储 |
|---|---|
| ![资源详情：内存](docs/images/fnos-memory.png) | ![资源详情：存储](docs/images/fnos-storage.png) |

资源详情：网络

![资源详情：网络](docs/images/fnos-network.png)

**监控电脑状态。** 上面四张卡片分别是处理器、内存、显卡和磁盘，下面是网络和占用处理器最多的进程：

![电脑信息页](docs/images/pc.png)

**和小智对话。** 对话时显示设备自带的原厂对话界面：

![对话界面](docs/images/dialog.png)

**调整设备的设置。** 设置页有四张卡片：息屏时间、立即息屏、屏幕亮度和原厂设置。

![设置页](docs/images/settings.png)

## 四、特点与原理

主要特点：

- **画面稳定**：我的界面和原厂桌面不会互相覆盖，空闲时画面不闪烁。
- **不改原厂系统**：所有文件都放在设备的 `/var/upgrade` 目录里，删掉这些文件就恢复原状。
- **拿来就能用**：仓库里带有全部编译好的文件，不需要自己编译。
- **按键分工明确**：设备上的五个按键都有固定的作用，见"日常使用"里的按键表。

小智的功能来自开源项目 [xiaozhi-zhiban](https://github.com/moyu929/xiaozhi-zhiban)。我和它最大的区别，就是为设备的屏幕重新设计了界面，详见"与 xiaozhi-zhiban 的区别"。

原理可以用三句话说明：

1. **小智**：把上游项目 [xiaozhi-zhiban](https://github.com/moyu929/xiaozhi-zhiban) 的两个程序文件 `xwebd` 和 `sair` 放进设备的 `/var/upgrade` 目录，由它们代替已经停止运营的原厂语音助手。原厂系统不动。
2. **界面**：xzui 在屏幕上画出各个信息页面。它请系统运行一个什么都不做的"占位模块"（`videochat.so`），原厂桌面因此停止重画自己的画面，屏幕就不会闪烁。
3. **对话**：小智开始对话时，xzui 把屏幕让给原厂的对话界面；对话结束后，xzui 再接管屏幕。

更详细的说明见"十、进阶说明"里的"工作原理"。

## 五、快速开始

仓库里已经带有全部编译好的文件：自制界面 `xzui`、占位模块 `videochat.so`、小智的 `xwebd` 和 `sair`。按照下面的步骤把它们安装到设备上即可，不需要自己编译。

整个过程如下。命令里没有特别说明的，都在电脑上、本仓库的根目录里执行：

```bash
# 1) 让设备连上 Wi-Fi，用 USB 线开启 telnet，查出设备的 IP 地址
adb devices && adb shell                  # 进入设备的命令行
busybox telnetd -p 23 -l /bin/sh          # 这一条和下一条在设备的命令行里执行
ifconfig wlan0 | grep "inet addr"

# 2) 回到电脑的命令行，告诉脚本设备的地址，测试连接
export ZIB_HOST=设备IP                     # Windows PowerShell 写成 $env:ZIB_HOST="设备IP"
python scripts/device.py "cat /proc/uptime"

# 3) 安装：启动文件服务，把安装脚本放到设备上运行，然后重启
python -m http.server 8099                 # 在仓库根目录执行，这个窗口要保持打开
python scripts/push_device.py device/install.sh /tmp/install.sh 755
python scripts/device.py "sh /tmp/install.sh 电脑IP"
python scripts/device.py "reboot"

# 4) 到 xiaozhi.me 绑定设备，关闭这台设备的 OTA 升级，再关闭对话结束时播放的原厂动画
# 5) 重启约 35 秒后进入自制界面，逐项检查
```

每一步的详细做法见下面的小节。可选的功能（Home Assistant、语音控制、NAS 信息、电脑状态、语音唤醒）在"七、可选功能"里。

**需要准备：**

| 需要 | 说明 |
|---|---|
| 智伴 1X（GS705B） | 只在这一款机型上验证过 |
| Wi-Fi | 设备和电脑要连接到同一个局域网 |
| USB 数据线和 adb 工具 | 用来给设备开启 telnet，只需要做一次 |
| 电脑 | 需要 Python 3 |
| 小智账号 | 在 [xiaozhi.me](https://xiaozhi.me) 注册，用于语音对话 |
| Home Assistant（可选） | 用来控制家里的设备。不接入时，智能家居页会提示还没有配置 |
| 飞牛 NAS（可选） | 用来显示 NAS 的资源监控。不接入时没有这一页 |

### 1. 连接 Wi-Fi，开启 telnet

这一步分三小步：先让设备连上 Wi-Fi，再用 USB 线开启 telnet，最后查出设备的 IP 地址。

**先让设备连上 Wi-Fi。**

1. 用电池给设备开机。开机时先不要插 USB 线，否则设备会进入充电模式，原厂界面显示不正常，后面的步骤无法进行。
2. 设备开机后，在它的原厂界面上打开"设置"，选择"WIFI连网"，选中你的 Wi-Fi 并输入密码。
3. 让电脑连接到和设备同一个局域网的 Wi-Fi。

**再用 USB 线开启 telnet。** 设备开机完成后，用 USB 线连接设备和电脑，然后在电脑上执行：

```bash
adb devices        # 应当列出一台设备
adb shell          # 进入设备的命令行
```

如果 `adb devices` 显示设备是 offline 状态，说明设备进入了充电模式。拔掉 USB 线，让设备用电池重新开机，再连接。

这时电脑上显示的是设备的命令行，输入的命令都在设备上执行。执行下面这条命令，开启 telnet。之后可以拔掉 USB 线：

```bash
busybox telnetd -p 23 -l /bin/sh
```

**最后查出设备的 IP 地址。** 在设备的命令行里执行：

```bash
ifconfig wlan0 | grep "inet addr"
```

输出里 `inet addr:` 后面的就是设备的 IP 地址，例如 `192.168.1.100`。把它记下来，后面的步骤都要用到。也可以在路由器的管理页面里查看这台设备的地址。

输入 `exit`，回到电脑的命令行。

后面所有的脚本都通过网络连接设备，所以要先告诉脚本设备的地址。把下面的 `设备IP` 换成刚才查到的地址。

Windows PowerShell：

```powershell
$env:ZIB_HOST="设备IP"
```

Linux 或者 macOS：

```bash
export ZIB_HOST=设备IP
```

这个设置只在当前这个命令行窗口里有效，新开一个窗口后要重新设置。没有设置 `ZIB_HOST` 时，脚本会提示你先设置，并且不会连接任何设备。

测试连接：

```bash
python scripts/device.py "cat /proc/uptime"
```

能打印出设备的运行时间，说明连接成功。

### 2. 安装

1. 确认仓库的 `prebuilt/` 目录里有小智的两个程序文件 `xwebd` 和 `sair`。它们已经放在仓库里，可以直接使用。这两个文件来自开源项目 [xiaozhi-zhiban](https://github.com/moyu929/xiaozhi-zhiban)，原样收录，没有改动；来源和许可证说明见 `prebuilt/LICENSE-xiaozhi-zhiban.txt`。
2. 在电脑上启动文件服务。第一次运行时 Windows 会弹出防火墙提示，请点击"允许访问"。这个窗口要保持打开：

   ```bash
   python -m http.server 8099
   ```

3. 把安装脚本放到设备上并运行。把下面的 `电脑IP` 换成电脑的局域网地址：

   ```bash
   python scripts/push_device.py device/install.sh /tmp/install.sh 755
   python scripts/device.py "sh /tmp/install.sh 电脑IP"
   ```

   看到"安装完成"后重启设备：

   ```bash
   python scripts/device.py "reboot"
   ```

### 3. 绑定小智

设备重启后，查看设备码：

```bash
python scripts/device.py "wget -q -O- http://127.0.0.1:8080/api/assistant/status"
```

输出里的 `activation_code` 就是设备码。登录 [xiaozhi.me](https://xiaozhi.me)，添加设备并输入它。如果控制台里有针对这台设备的 OTA 升级选项，请关闭它：云端的升级包是给其他硬件用的。

再执行下面两条命令，关闭小智每次对话结束时播放的原厂动画。这个动画会和自制界面重叠，造成闪烁。把 `设备IP` 换成第 1 步查到的地址：

```bash
curl -X PUT -H "Content-Type: application/json" -d "{\"boot_push_disable\":1}" http://设备IP:8080/api/assistant/config
python scripts/device.py "touch /var/upgrade/.boot_push_disable; sync"
```

### 4. 检查

重启后约 35 秒，屏幕显示自制界面。逐项检查：

1. 按顶部的对话键，进入对话界面，可以和小智说话。
2. 对话中按主页键，回到自制界面。
3. 对话结束后，自动回到自制界面，画面不闪烁。
4. 按音量键，弹出音量条，声音的大小有变化。
5. 向左滑动到最后一页，可以看到设置页。

## 六、日常使用

- 开机约 35 秒后，自动进入自制界面。
- 按顶部的对话键，约 0.1 秒进入对话界面。
- 对话结束后，自动回到自制界面。
- 页面从顶栏下面一直铺到屏幕最下面。最后一页是设置页，可以设定息屏时间和屏幕亮度。

| 按键 | 空闲时 | 对话中 |
|---|---|---|
| 顶部的对话键 | 开始对话 | 不处理 |
| 返回键 | 关闭打开的设备控制面板 | 退出对话 |
| 主页键 | 回到设备列表的最上面 | 退出对话 |
| 音量加、音量减 | 调节音量 | 由原厂对话界面处理 |

音量键调节的是设备的系统音量，和原厂桌面上的音量设置是同一个，每按一次变化一档。按下时屏幕上会弹出音量条，3 秒后自动消失。

**设置页。** 界面的最后一页是设置页，有四项功能。不进这一页、不点里面的按钮时，设备的行为和原来完全一样。

| 功能 | 说明 |
|---|---|
| 息屏时间 | 默认是"常亮"，屏幕一直亮着。选了 30 秒、1 分钟或 5 分钟后，超过这段时间没有操作，屏幕会自动关闭。选择会保存下来，重启后仍然有效 |
| 立即息屏 | 按下后屏幕马上关闭 |
| 屏幕亮度 | 四档可选：最亮、亮、标准、较暗。选择会保存下来，重启后仍然有效。没有选过时，不去改动设备原来的亮度 |
| 打开原厂设置 | 打开设备自带的设置界面。在里面点左上角的按钮退出后，会自动回到本界面 |

屏幕关闭后：

- 点一下屏幕，或者按任意一个按键，屏幕就会点亮。点亮屏幕的那一下触摸不会点到屏幕上的东西。
- 小智开始对话时，屏幕会自动点亮。
- 息屏只关闭屏幕的背光，设备其余部分照常运行，语音助手也照常工作。

在原厂设置里，请不要修改和屏幕休眠、屏保有关的设置，也不要恢复出厂设置，否则自制界面可能无法正常显示。

## 七、可选功能

下面四项功能都是可选的。不做这些设置时，设备仍然可以和小智对话，界面上有智能家居页（提示还没有配置）和设置页。

### 1. 接入 Home Assistant

不接入时，界面会提示"还没有配置 Home Assistant"，其他功能不受影响。

1. 把 `device/xzui.conf.example` 复制一份，改名为 `xzui.conf`，放在本仓库的根目录。填入 Home Assistant 的地址和长期访问令牌。令牌在 Home Assistant 的"头像 → 安全 → 长期访问令牌"页面创建。
2. 把它放到设备上，然后重启设备：

   ```bash
   python scripts/push_device.py xzui.conf /var/upgrade/xzui.conf
   python scripts/device.py "reboot"
   ```

重启后，界面显示 Home Assistant 里的设备。连接正常时，顶栏的标题只显示"智能家居"；连接不上时，标题后面会多出红色的"连不上"。`xzui.conf` 里含有令牌，不要提交到代码仓库。

### 2. 接入 MCP：用语音控制设备、查询电脑状态

接入之后，小智在对话时可以调用 Home Assistant 和 Argus 的工具。电脑信息页的数据也来自这里，所以想让电脑信息页出现，也要做这一节。数据是怎样流动的，见"数据是怎么接进来的"，这里只写步骤。

**需要准备：**

| 需要 | 说明 |
|---|---|
| 一台一直开机的机器，我用的是飞牛 NAS | 用来运行 MCP 网关和 WS 桥。需要 Python 3，并安装 `requests` 和 `websockets` 两个库 |
| 小智智能体的 MCP 接入点地址 | 在小智控制台的智能体设置里找到 MCP 接入点，复制它的 WebSocket 地址 |
| 电脑上安装 [Argus](https://github.com/Ray-lea/Argus)（可选） | 只有需要电脑信息时才要 |
| 电脑和 NAS 加入同一个 Tailscale 网络（可选） | Argus 的转接服务默认只允许同一个 Tailscale 网络里的设备访问 |

**第 1 步：在 NAS 上运行 MCP 网关。** 程序是 `tools/mcp-gateway/aggregator.py`，用环境变量告诉它要合并哪些服务，不需要的服务不设置即可：

| 环境变量 | 填什么 |
|---|---|
| `HA_MCP_URL` | `http://<Home Assistant 的地址>:8123/api/mcp` |
| `HA_TOKEN` | Home Assistant 的长期访问令牌 |
| `PC_MCP_URL` | `http://<电脑的 Tailscale 地址>:8092/mcp` |
| `GATEWAY_PORT` | 监听的端口，默认是 8090 |

启动后，在浏览器里打开 `http://<NAS 的地址>:8090/mcp`，应当能看到每一项服务的工具数量。

**第 2 步：在 NAS 上运行 WS 桥。** 程序是 `tools/mcp-gateway/ws_bridge.py`，它把网关接到小智的 MCP 接入点。环境变量 `XIAOZHI_WS_URL` 填上面准备好的 WebSocket 地址；`AGG_URL` 是网关的地址，默认是 `http://127.0.0.1:8090/mcp`。

网关和 WS 桥都需要一直运行。我是把它们注册成了系统服务，开机自动启动。

**第 3 步：在电脑上运行 Argus 的转接服务。** 需要电脑信息时才做这一步。程序是 `tools/argus_mcp_http.py`。先自检，再把它设置为登录 Windows 后自动在后台运行：

```powershell
python tools\argus_mcp_http.py --selftest
powershell -ExecutionPolicy Bypass -File tools\argus_bridge_autostart.ps1 -Start
```

转接服务默认只监听电脑的 Tailscale 地址的 8092 端口，NAS 通过 `PC_MCP_URL` 访问它。它的输出写在仓库的 `logs` 目录里。Argus 没有安装在默认位置时，用 `--exe` 指定 `argus.exe` 的路径。不想让它自动运行时，执行 `powershell -ExecutionPolicy Bypass -File tools\argus_bridge_autostart.ps1 -Remove`。

**第 4 步：让设备显示电脑信息页。** 在设备的 `/var/upgrade/xzui.conf` 里加上下面两行，然后重启设备。`NAS地址` 换成 NAS 的局域网地址：

```
pc_host=NAS地址
pc_port=8090
```

**第 5 步：检查。** 对小智说"帮我看看电脑现在处理器的占用是多少"，或者"把客厅的灯关掉"，看它能不能调用对应的工具。

### 3. 显示 NAS 的信息

"飞牛信息"页显示一台 NAS 的处理器、内存、存储和网络信息。它是为飞牛 NAS 写的，其他能运行 Python 3 的 Linux 机器也可以按同样的办法提供数据。数据由 NAS 上的一个小程序 `tools/fnos-mon.py` 提供，它只依赖 Python 标准库。

1. 把 `tools/fnos-mon.py` 复制到 NAS 上并运行。它会在 8091 端口提供数据：

   ```bash
   python3 fnos-mon.py
   ```

   想让它开机自动运行，可以把它注册成系统服务，或者用 NAS 的任务计划在开机时启动它。

2. 在设备的 `/var/upgrade/xzui.conf` 里加上两行，然后重启设备。`NAS地址` 换成 NAS 的局域网地址：

   ```
   fn_host=NAS地址
   fn_port=8091
   ```

   修改的方法和接入 Home Assistant 时一样：先改电脑上的 `xzui.conf`，再用 `push_device.py` 放到设备上。

配置之后，界面里会多出"飞牛信息"这一页。总览页的四张卡片显示当前的概况，右上角的"资源详情"进入详情页，详情页左边的标签可以切换处理器、内存、存储、网络四页。

### 4. 语音唤醒

说"智伴智伴"唤醒小智，需要设备带有唤醒引擎的授权文件。设备上还有这份授权时，取出并放到设备上即可：

```bash
python scripts/wake_profile.py from-device
python scripts/device.py "reboot"
```

如果提示找不到授权，说明设备的授权分区里已经没有授权。以前备份过设备分区的话，可以用 `python scripts/wake_profile.py from-image <备份文件>` 从备份里找。都找不到时，只能用对话键唤醒。唤醒词是"智伴智伴"，不能修改。

## 八、常见问题

**屏幕闪烁怎么办？**

自制界面依靠一个"占位模块"（`videochat.so`）让原厂桌面停止重画画面。先确认它在设备上：`python scripts/device.py "ls -l /var/upgrade/videochat.so"`。再查看 xzui 的日志：

```bash
python scripts/device.py "cat /tmp/xzui.out"
```

日志里应当有一行 `module mode on`。如果是 `module mode off: placeholder module did not stay running`，说明占位模块在这台设备上无法保持运行，xzui 自动换用了备用的快速重绘办法。这时画面会有轻微闪烁，其他功能不受影响。

**Home Assistant 连不上？**

检查设备上的 `xzui.conf`：`python scripts/device.py "cat /var/upgrade/xzui.conf"`。地址要能从设备访问，令牌要正确。改完后重启设备。

**小智用语音控制不了设备，或者查询不到电脑状态？**

先在浏览器里打开 `http://<NAS 的地址>:8090/mcp`，确认 MCP 网关在运行，并且列出了应有的服务。再确认 WS 桥在运行，并且 `XIAOZHI_WS_URL` 填的是小智控制台里 MCP 接入点的地址。如果日志里出现 `1009 (message too big)`，说明工具清单太长了，原因和办法见"数据是怎么接进来的"。

**电脑信息页显示"电脑离线"？**

检查电脑上的 Argus 转接服务是否在运行，以及 NAS 能不能通过 `PC_MCP_URL` 访问它。转接服务只监听电脑的 Tailscale 地址，NAS 和电脑要在同一个 Tailscale 网络里。

**怎么查看设备上正在运行什么？**

```bash
python scripts/device.py "cat /tmp/xzui.out"                    # 自制界面的日志
python scripts/device.py "tail -20 /var/upgrade/xiaozhi.log"    # 小智的日志
python scripts/device.py "dmesg | grep applib"                  # 原厂应用的切换记录
```

**设备文件怎么备份？**

```bash
python scripts/backup_device.py
```

备份保存在 `backup/` 目录里，其中含有令牌，不要公开。

## 九、恢复原状

所有文件都在设备的 `/var/upgrade` 目录里，按影响范围从小到大：

1. **只停用自制界面，保留小智**：删除 `/var/upgrade/boot_watchdog.sh`，然后重启。
2. **完全恢复原状**：删除 `/var/upgrade` 里的 `xzui`、`videochat.so`、`xwebd`、`sair`、`test.sh`、`boot_watchdog.sh`、`xzui.conf`、`xzui_prefs`、`duilite_profile.txt`，然后重启。

## 十、进阶说明

### 1. 工作原理

设备的原厂桌面程序（称为 launcher）一直占用屏幕，并且不断重画画面。第三方程序如果直接往屏幕上画自己的界面，就会和 launcher 的画面交替出现，看起来一直在闪烁。

我的做法由三部分组成：

| 部分 | 文件 | 作用 |
|---|---|---|
| 小智 | `xwebd`、`sair`（来自上游项目） | 语音助手。替换掉已经停止运营的原厂语音服务 |
| 自制界面 | `xzui` | 显示各个信息页面，也就是上面效果图里的画面 |
| 占位模块 | `videochat.so` | 让 launcher 停止重画画面 |

launcher 有一个特性：运行一个"应用模块"期间，它不再重画自己的桌面。占位模块就是一个什么都不做的应用模块，约 6 KB。xzui 启动后，请系统运行占位模块，launcher 从此不再重画，屏幕上的内容完全由 xzui 决定。

占位模块借用了原厂应用 `videochat` 的名字，因为系统只接受原厂已有的应用名。这会使原厂的"视频聊天"功能失效，其他功能不受影响。

对话时，xzui 把屏幕让给原厂的对话界面；对话结束后再接管屏幕。xzui 通过查看小智的日志，判断对话何时开始、何时结束。

### 2. 数据是怎么接进来的

这台设备上的数据分两条通路：一条给语音助手，一条给屏幕。

**语音：通过小智的 MCP 服务接入。** 小智的智能体可以配置 MCP 接入点。配置之后，小智在对话时就能调用外部工具。我把家里的两项服务接进了这个接入点，所以可以用语音控制家里的设备、查询电脑的状态：

| 接入的服务 | 它提供什么 | 我用它来做什么 |
|---|---|---|
| Home Assistant 的 MCP 服务 | 控制设备、查询设备状态的工具 | 用语音开关灯、调空调温度 |
| [Argus](https://github.com/Ray-lea/Argus) 任务管理器的 MCP 服务 | 查询电脑状态的工具，都是只读的 | 用语音问电脑的处理器占用、内存占用，以及哪些程序占用得最多 |

[Argus](https://github.com/Ray-lea/Argus) 是一个开源的 Windows 任务管理器，自带 MCP 接口。我的电脑上装的就是它，电脑信息页显示的也是它测量到的数据。

小智的接入点只能填一个地址，而我有两项服务。所以我在 NAS 上运行了一个 MCP 网关，把它们合并成一个，再接到小智的接入点上：

```
设备上的小智 ◄── 小智云端 ◄── WS 桥（NAS 上）◄── MCP 网关（NAS 上）──┬── Home Assistant 的 MCP 服务
                                                                    └── 电脑上的转接服务 ── Argus 的 MCP 接口
```

其中"电脑上的转接服务"是我写的一个很小的程序。Argus 的 MCP 接口只能通过标准输入输出通信，网络上访问不到，这个程序把它的接口转成 HTTP，供 MCP 网关访问。

**屏幕：各个页面有自己的数据来源。**

| 页面 | 数据从哪里来 |
|---|---|
| 智能家居页 | 直接读取 Home Assistant 的接口 |
| 电脑信息页 | 通过 MCP 网关，调用 Argus 的查询工具 |
| 飞牛信息页 | 读取 NAS 上的一个监控小程序 `fnos-mon.py` |

智能家居页和飞牛信息页没有经过 MCP，它们直接读取各自的数据。只有电脑信息页和语音助手走的是 MCP 这一条通路。具体的接入步骤见"七、可选功能"。

**MCP 的长度限制。** 小智云端和 MCP 服务之间的连接，对单条消息的大小有限制。我实测过：工具清单在 67 KB 左右时，连接刚建立就会被断开（错误码 1009，意思是消息太大），小智完全不知道有哪些工具；把清单压缩到 28.9 KB 之后，就可以长期正常使用。

所以 WS 桥（`tools/mcp-gateway/ws_bridge.py`）在工具清单和工具的返回结果经过时，都会把它们控制在 28000 字节以内：

- **工具清单**：去掉参数定义里用不到的说明，只保留参数名、类型和可选值；说明文字按剩余的空间决定保留多长。工具特别多的时候，还可以选择不把某几类工具报给小智。比如 Home Assistant 的配置类工具（管理区域、设备的设置等，语音里用不到），我就没有报给小智。
- **工具的返回结果**：先去掉多余的空白；如果还是太长，就截断，并在结尾告诉小智结果被截断了，让它缩小查询范围后再试。

### 3. 与 xiaozhi-zhiban 的区别

[xiaozhi-zhiban](https://github.com/moyu929/xiaozhi-zhiban) 让这台设备用上小智：它替换掉设备原来的语音助手，提供语音唤醒和对话，并附带一个在电脑浏览器里使用的控制面板。我直接使用了它的两个程序文件 `xwebd` 和 `sair`（在 `prebuilt/` 目录里），没有改动，所以小智的功能和上游是一样的。它附带的网页控制面板连接的是 `xwebd`，这个程序我也原样保留着。

**最大的区别是设备屏幕上的界面。** xiaozhi-zhiban 主要解决的是"这台设备能不能用上小智"，它没有为设备的屏幕设计空闲时的画面，对话时在屏幕底部显示回复的字幕；管理设备要在电脑上打开网页控制面板。我在这个基础上，为设备屏幕重新设计了界面，也就是上面效果图里的 xzui：

| 方面 | xiaozhi-zhiban | 我的做法 |
|---|---|---|
| 空闲时屏幕显示的内容 | 没有专门设计 | 信息面板：Home Assistant 里的设备、NAS 的资源监控、电脑的状态 |
| 控制家里的设备 | 用语音 | 直接在设备屏幕上点设备的卡片，打开控制面板来开关、调温度、调亮度 |
| 对话时的画面 | 在屏幕底部显示回复的字幕 | 设备自带的原厂对话界面 |
| 画面是否稳定 | 不涉及 | 原厂桌面停止重画，空闲时画面不闪烁 |
| 设备上的按键 | 不涉及 | 五个按键都有明确的分工，见"日常使用"里的按键表 |
| 管理这台机器人 | 在电脑的网页控制面板里 | 网页控制面板照常可用；设备屏幕上另外有一个设置页：息屏时间、屏幕亮度、立即息屏、打开原厂设置 |

简单地说：想在这台设备上使用小智，用 xiaozhi-zhiban 就可以；还想让设备的屏幕变成一块能看、能点的信息面板，就可以在这个基础上加上我做的界面。

### 4. 修改界面

界面的源码在 `lvapp/` 目录里，用的是 LVGL 8.3 界面库。**动手修改之前，请先读 [AGENTS.md](AGENTS.md)。** 那里写明了：

- 不能做的事情。这个界面和设备的原厂系统共用一块屏幕，有些看起来普通的改法会让设备闪烁、黑屏或者反复重启。
- 可以修改的内容和对应的位置。
- 修改之后必须做的验证，以及用来调试的开关。

如果让 AI 编程助手来修改，请让它先阅读 `AGENTS.md`，并且每次只改一件事。

### 5. 从源码编译

仓库里已经带有全部编译好的文件，不需要自己编译。只有修改了界面的源码，才需要按下面的步骤重新编译 xzui 和占位模块：

1. 准备一台 Linux 电脑（或 NAS），安装交叉编译工具链，下载界面库的源码，并启动一个 HTTP 文件服务：

   ```bash
   sudo apt install gcc-arm-linux-gnueabihf
   git clone -b release/v8.3 https://github.com/lvgl/lvgl.git /tmp/lvgl
   mkdir -p /tmp/zib-serve && cd /tmp/zib-serve && python3 -m http.server 8099
   ```

2. 在电脑上、本仓库的根目录下执行。脚本通过 SSH 在 Linux 电脑上编译：

   ```bash
   export FNOS_HOST=Linux电脑的地址 FNOS_USER=SSH用户名 FNOS_PW='SSH密码'
   python scripts/build_placeholder.py
   python scripts/build_xzui.py
   ```

编译结果放在 Linux 电脑的 `/tmp/zib-serve` 目录里，把它复制到本仓库的 `prebuilt/` 目录即可。更多说明见两个脚本开头的注释。

## 十一、仓库结构

```
.
├── README.md
├── AGENTS.md                        修改界面之前必须读的说明：哪些不能改、哪些可以改、改完怎样验证
├── LICENSE
├── prebuilt/                        编译好的文件，直接放到设备上使用
│   ├── xzui                         自制界面
│   ├── videochat.so                 占位模块
│   ├── xwebd、sair                   小智的两个程序文件，来自 xiaozhi-zhiban，原样收录
│   ├── sha256.txt                   上面四个文件的校验值
│   ├── LICENSE-xiaozhi-zhiban.txt   xwebd 和 sair 的来源和许可证
│   └── LICENSE-LVGL.txt             界面库 LVGL 的许可证
├── device/                          放到设备上的文件
│   ├── install.sh                   安装脚本：从电脑的文件服务下载各个文件
│   ├── test.sh、boot_watchdog.sh     两个开机脚本
│   └── xzui.conf.example            运行配置的模板（Home Assistant 的地址和令牌等）
├── lvapp/                           自制界面的源码：xzlv.c 是界面，xz_ha.c 是数据，其余是编译时用到的文件
├── src/xzmod/                       占位模块的源码 xzmod.c，以及调试工具 xzlaunch.c
├── scripts/                         在电脑上运行的脚本
│   ├── device.py                    在设备上执行命令
│   ├── push_device.py               把电脑上的小文件写到设备上
│   ├── snapshot.py                  抓取设备屏幕
│   ├── backup_device.py             备份设备上的文件
│   ├── wake_profile.py              取出唤醒引擎的授权文件
│   ├── build_xzui.py                编译 xzui
│   └── build_placeholder.py         编译占位模块
├── tools/
│   ├── mcp-gateway/                 MCP 网关 aggregator.py 和 WS 桥 ws_bridge.py，运行在 NAS 上
│   ├── argus_mcp_http.py            电脑上运行：把 Argus 的 MCP 接口转成 HTTP
│   ├── argus_bridge_autostart.ps1   把上面的转接服务设置为登录 Windows 后自动运行
│   ├── fnos-mon.py                  NAS 上运行的监控程序，为飞牛信息页提供数据
│   ├── ha_tmpl_make.py、chk_tmpl.py  生成和检查发给 Home Assistant 的请求模板
│   ├── mkota_pack.py                把镜像打包成设备认得的官方升级包格式（高级用途，平时用不到）
│   └── 其他 .c 文件                  调试屏幕和触摸时用的小工具
└── docs/images/                     本文用的截图
```

## 十二、免责声明

- **非官方**：本项目与智伴、Actions 半导体、小智官方均无关联，不是官方项目，也没有得到官方的支持。
- **商标**："智伴"、"小智"等名称归各自的权利人所有，文中提及只是为了说明适用的设备和服务。
- **不含原厂固件**：本仓库不包含设备原厂固件的任何内容。`prebuilt/` 目录里的 `xwebd` 和 `sair` 来自开源项目 [xiaozhi-zhiban](https://github.com/moyu929/xiaozhi-zhiban)，原样收录。
- **风险自负**：改造设备有风险，包括设备无法启动、失去保修。请自行评估并承担后果。建议动手之前，先按"常见问题"里的办法备份设备上的文件。
- **合规使用**：只用于你本人拥有、或者获准处置的设备。
- **无担保**：本仓库的代码按 MIT 许可"按原样"提供，作者不对任何损失负责。

## 十三、致谢与许可

我用到了以下开源项目，在此表示感谢：

| 项目 | 用途 | 许可 |
|---|---|---|
| [78/xiaozhi-esp32](https://github.com/78/xiaozhi-esp32) 与 [xiaozhi.me](https://xiaozhi.me) | 小智语音助手 | 请参阅上游仓库 |
| [moyu929/xiaozhi-zhiban](https://github.com/moyu929/xiaozhi-zhiban) | 把小智移植到这台设备的程序。`prebuilt/` 目录里的 `xwebd` 和 `sair` 来自这个仓库，原样收录，没有改动 | MIT，许可证全文见 `prebuilt/LICENSE-xiaozhi-zhiban.txt` |
| [LVGL](https://github.com/lvgl/lvgl) | 嵌入式界面库。`prebuilt/xzui` 里编译进了它；自己编译 xzui 时也需要它 | MIT，许可证全文见 `prebuilt/LICENSE-LVGL.txt` |
| [Ray-lea/Argus](https://github.com/Ray-lea/Argus) | Windows 任务管理器。电脑信息页的数据和语音查询电脑状态，用的都是它的 MCP 接口。它需要自行安装，不包含在本仓库里 | AGPL-3.0 |
| [stb_truetype.h](https://github.com/nothings/stb) | 字体渲染，文件在 `lvapp/stb_truetype.h` | 公有领域或 MIT |

本仓库自己的代码采用 [MIT 许可证](LICENSE)。
