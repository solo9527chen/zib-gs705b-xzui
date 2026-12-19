# -*- coding: utf-8 -*-
"""编译 launcher 占位模块（xzmod.so）和调试工具 xzlaunch，发布到编译机上的 HTTP 文件服务。
用法（在电脑上、仓库根目录下执行）: python scripts/build_placeholder.py
环境变量同 scripts/build_xzui.py（FNOS_HOST、FNOS_PW 必须设置）。

占位模块的要求:
  - 不依赖 libc（NEEDED 为空），未定义符号只能是 launcher 已经加载的那几个函数；
  - 必须带传统的 DT_HASH 哈希表。设备的动态加载器（uClibc 0.9.33）不认 GNU_HASH，
    而交叉编译器默认只生成 GNU_HASH，所以要加 -Wl,--hash-style=sysv。"""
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
PUBLISH = os.environ.get('SERVE_DIR', '/tmp/zib-serve')   # HTTP 文件服务的根目录
ALLOWED = {'applib_init', 'applib_quit', 'register_sys_dispatcher', 'unregister_sys_dispatcher',
           'get_msg', 'dispatch_msg'}

c = paramiko.SSHClient()
c.set_missing_host_key_policy(paramiko.AutoAddPolicy())
c.connect(HOST, username=USER, password=PW, timeout=20, banner_timeout=20, auth_timeout=20)
s = c.open_sftp()
s.put(os.path.join(ROOT, 'src', 'xzmod', 'xzmod.c'), '/tmp/xzmod.c')
s.put(os.path.join(ROOT, 'src', 'xzmod', 'xzlaunch.c'), '/tmp/xzlaunch.c')
s.close()


def run(cmd, timeout=180):
    i, o, e = c.exec_command(cmd, timeout=timeout)
    return o.read().decode('utf-8', 'replace') + e.read().decode('utf-8', 'replace')


out = run('cd /tmp && rm -f xzmod.so && arm-linux-gnueabihf-gcc -shared -fPIC -Os -fno-builtin -fno-stack-protector '
          '-nostdlib -Wall -Wl,--hash-style=sysv -o xzmod.so xzmod.c 2>&1 | grep -v chdir; test -f xzmod.so && echo BUILD_OK || echo BUILD_FAILED; '
          'echo "--- U ---"; arm-linux-gnueabihf-nm -D xzmod.so 2>/dev/null | grep " U " | sed "s/^ *U *//"; '
          'echo "--- NEEDED ---"; arm-linux-gnueabihf-readelf -d xzmod.so 2>/dev/null | grep NEEDED || echo none; '
          'echo "--- HASH ---"; arm-linux-gnueabihf-readelf -d xzmod.so 2>/dev/null | grep -E "[(]HASH[)]|GNU_HASH"; '
          'echo "--- main ---"; arm-linux-gnueabihf-nm -D xzmod.so 2>/dev/null | grep -w main; '
          'ls -la xzmod.so 2>&1')
print(out)
if 'BUILD_OK' not in out:
    c.close(); sys.exit(1)
if '(HASH)' not in out.split('--- HASH ---')[1].split('--- main ---')[0]:
    print('中止：没有传统的 DT_HASH 哈希表，设备加载不了')
    c.close(); sys.exit(1)
undef = {l.strip() for l in out.split('--- U ---')[1].split('--- NEEDED ---')[0].split('\n') if l.strip()}
extra = undef - ALLOWED
if extra:
    print('中止：出现了不允许的未定义符号:', ' '.join(sorted(extra)))
    c.close(); sys.exit(1)
if 'main' not in out.split('--- main ---')[1]:
    print('中止：没有导出 main')
    c.close(); sys.exit(1)
print(run('cd %s && [ -f xzmod.so ] && cp -f xzmod.so xzmod.so.bak_prev; '
          'cp -f /tmp/xzmod.so xzmod.so && md5sum xzmod.so && echo PUBLISH_OK' % PUBLISH))
print(run('cd /tmp && rm -f xzlaunch && arm-linux-gnueabihf-gcc -O2 -static -DXZLAUNCH_MAIN -o xzlaunch xzlaunch.c 2>&1 | grep -v chdir; '
          'test -x xzlaunch && cp -f xzlaunch %s/xzlaunch && md5sum %s/xzlaunch && echo LAUNCH_OK' % (PUBLISH, PUBLISH)))
c.close()
