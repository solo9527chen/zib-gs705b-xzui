# -*- coding: utf-8 -*-
"""编译 xzui（界面程序）并发布到编译机上的 HTTP 文件服务，供设备下载。
一条 SSH 连接完成：推送源码 -> （首次）生成 LVGL 配置 -> 交叉编译 -> 发布。

用法（在电脑上、仓库根目录下执行）:
    python scripts/build_xzui.py            编译并发布（发布前的旧版本保存为 xzlv.bak_prev）
    python scripts/build_xzui.py --no-pub   只编译，不发布

需要的环境变量:
    FNOS_HOST  编译机的地址，必须设置
    FNOS_PW    编译机的 SSH 密码，必须设置
可选的环境变量:
    FNOS_USER  SSH 用户名，默认用当前登录用户的名字
    LVAPP_DIR  编译机上的编译目录，默认 /tmp/lvapp
    LVGL_DIR   编译机上 LVGL 源码的目录，默认 /tmp/lvgl
    SERVE_DIR  HTTP 文件服务的根目录（设备从这里下载文件），默认 /tmp/zib-serve

编译机上的准备（一次）: 装好交叉工具链 arm-linux-gnueabihf-gcc，
    git clone -b release/v8.3 https://github.com/lvgl/lvgl.git /tmp/lvgl
    并启动一个 HTTP 文件服务，例如:
        mkdir -p /tmp/zib-serve && cd /tmp/zib-serve && python3 -m http.server 8099
    设备通过 http://<编译机地址>:8099/<文件名> 下载编译结果。

Home Assistant 的地址和令牌不需要在编译时提供：程序运行时读设备上的 /var/upgrade/xzui.conf。
lvapp/ha_config.h 不存在时，自动使用 lvapp/ha_config.example.h。"""
import os, sys, paramiko

HOST = os.environ.get('FNOS_HOST', '')
USER = os.environ.get('FNOS_USER', os.getlogin() if hasattr(os, 'getlogin') else '')
PW = os.environ.get('FNOS_PW')
if not PW:
    print('请先设置环境变量 FNOS_PW（编译机的 SSH 密码）。PowerShell 里例如: $env:FNOS_PW="你的密码"')
    sys.exit(2)
if not HOST:
    print('请先设置环境变量 FNOS_HOST（编译机的地址）。')
    sys.exit(2)
ROOT = os.environ.get('XZ_ROOT') or os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
RDIR = os.environ.get('LVAPP_DIR', '/tmp/lvapp')
LVGL = os.environ.get('LVGL_DIR', '/tmp/lvgl')
PUBLISH = os.environ.get('SERVE_DIR', '/tmp/zib-serve')   # HTTP 文件服务的根目录
SRC = ['xzlv.c', 'xz_ha.c', 'xz_ha.h', 'ha_tmpl.h', 'ha_config.h', 'Makefile', 'gen_conf.py', 'stb_truetype.h']

def local(name):                     # 本地的源文件路径。ha_config.h 没有时用模板
    if name == 'ha_config.h' and not os.path.exists(os.path.join(ROOT, 'lvapp', 'ha_config.h')):
        return os.path.join(ROOT, 'lvapp', 'ha_config.example.h')
    return os.path.join(ROOT, 'lvapp', name)

c = paramiko.SSHClient()
c.set_missing_host_key_policy(paramiko.AutoAddPolicy())
c.connect(HOST, username=USER, password=PW, timeout=20, banner_timeout=20, auth_timeout=20)


def run(cmd, timeout=1500):
    i, o, e = c.exec_command(cmd, timeout=timeout)
    return o.read().decode('utf-8', 'replace') + e.read().decode('utf-8', 'replace')


out = run('which arm-linux-gnueabihf-gcc; test -d %s/src && echo LVGL_OK || echo LVGL_MISSING; '
          'md5sum %s/xzlv 2>&1' % (LVGL, PUBLISH))
print('[编译机环境]\n' + out)
if 'arm-linux-gnueabihf-gcc' not in out or 'LVGL_MISSING' in out:
    print('中止：编译机上没有交叉工具链，或者没有 LVGL 源码（%s）。' % LVGL)
    c.close(); sys.exit(2)

s = c.open_sftp()
try:
    s.mkdir(RDIR)
except OSError:
    pass
for f in SRC:
    s.put(local(f), RDIR + '/' + f)
s.close()
print('源码已同步:', ' '.join(SRC))

out = run('cd %s && { [ -f lv_conf.h ] || python3 gen_conf.py %s/lv_conf_template.h lv_conf.h; } && '
          'rm -f build/xzlv.stripped && touch xzlv.c xz_ha.c && '
          'make -j8 2>&1 | grep -iE "error|undefined|warning: .*xz(lv|_ha)\\.c|stripped" | tail -15; '
          'test -x build/xzlv.stripped && echo BUILD_OK || echo BUILD_FAILED; md5sum build/xzlv.stripped 2>&1' % (RDIR, LVGL))
print('[编译]\n' + out)
if 'BUILD_OK' not in out:
    c.close(); sys.exit(1)

if '--no-pub' not in sys.argv:
    out = run('mkdir -p %s && cd %s && { [ -f xzlv ] && cp -f xzlv xzlv.bak_prev || true; }; '
              'cp -f %s/build/xzlv.stripped %s/xzlv && '
              'cp -f %s/build/xzlv.stripped xzlv && md5sum xzlv xzlv.bak_prev && echo PUBLISH_OK' % (PUBLISH, PUBLISH, RDIR, PUBLISH, RDIR))
    print('[发布]\n' + out)
c.close()
print('完成' if '--no-pub' in sys.argv else ('已发布，设备可以执行 wget 下载' if 'PUBLISH_OK' in out else '没有发布'))
