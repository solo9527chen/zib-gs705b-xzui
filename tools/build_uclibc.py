# -*- coding: utf-8 -*-
"""用 uClibc 工具链在编译机（飞牛）上编译一个程序，可以链接设备上的原厂库。一次 SSH 连接完成上传、编译、取回。
用法（在项目目录里执行，需要先设置环境变量 FNOS_PW）:
    python tools/build_uclibc.py <源文件> [<源文件>...] [--libs "<链接的库>"] [--out "<本地的输出文件>"]

输出文件的名字取自第一个源文件的名字（去掉 .c）。编译结果放在编译机的文件服务目录里:
    /vol2/@appshare/zhiban-serve/xzbuild/<输出名>/<输出名>
设备可以用 wget http://<编译机的地址>:8099/xzbuild/<输出名>/<输出名> 下载。
指定 --out 时，同时把结果取回到本地这个路径。
头文件 applib_api.h（原厂接口的逆向结果，来自 analysis\\tojoevan）会自动一起上传。"""
import hashlib
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)
import fnos_run  # noqa: E402  (复用它的 SSH 连接和命令执行)

REMOTE_ROOT = '/vol2/@appshare/zhiban-serve/xzbuild'
SDK = REMOTE_ROOT + '/arm-buildroot-linux-uclibcgnueabi_sdk-buildroot'
STOCKLIB = REMOTE_ROOT + '/stocklib'
# 原厂接口的头文件 applib_api.h 来自 https://github.com/tojoevan/xiaozhi-zhiban-1x （device/assistant/include/reverse/），
# 没有随本仓库分发。下载后放在 src/xzstub/ 目录里即可
HEADER = os.path.join(ROOT, 'src', 'xzstub', 'applib_api.h')
CFLAGS = ('-Wall -Os -g0 -mcpu=cortex-a5 -mfloat-abi=soft -no-pie '
          '--sysroot=$SYSROOT -I. -D_GNU_SOURCE')


def main():
    a = sys.argv[1:]
    libs, out = '-lapplib -lapconfig -lconfigpart', None
    srcs = []
    i = 0
    while i < len(a):
        if a[i] == '--libs':
            libs, i = a[i + 1], i + 2
        elif a[i] == '--out':
            out, i = a[i + 1], i + 2
        else:
            srcs.append(a[i])
            i += 1
    if not srcs:
        sys.exit(__doc__)
    name = os.path.splitext(os.path.basename(srcs[0]))[0]
    rdir = REMOTE_ROOT + '/' + name
    rbin = rdir + '/' + name

    c = fnos_run.connect()
    try:
        fnos_run.run(c, 'mkdir -p %s' % rdir)
        sftp = c.open_sftp()
        for s in srcs:
            sftp.put(s, rdir + '/' + os.path.basename(s))
        if os.path.exists(HEADER):
            sftp.put(HEADER, rdir + '/applib_api.h')
        cmd = ('cd {d} && export PATH={sdk}/bin:$PATH SYSROOT={sdk}/arm-buildroot-linux-uclibcgnueabi/sysroot && '
               'arm-buildroot-linux-uclibcgnueabi-gcc {flags} {srcs} -L{lib} -Wl,--no-as-needed {libs} '
               '-Wl,--allow-shlib-undefined -Wl,-rpath,/usr/lib -lpthread -lrt -rdynamic -o {bin}.new 2>&1 | head -30; '
               'test -s {bin}.new || exit 1; '
               'arm-buildroot-linux-uclibcgnueabi-strip --strip-unneeded {bin}.new && cp {bin}.new {bin} && '
               'ls -l {bin} && md5sum {bin}'
               .format(d=rdir, sdk=SDK, flags=CFLAGS, srcs=' '.join(os.path.basename(s) for s in srcs),
                       lib=STOCKLIB, libs=libs, bin=rbin))
        rc, o, e = fnos_run.run(c, cmd, timeout=300)
        print(o.strip())
        if e.strip():
            print('[stderr] ' + e.strip()[:300])
        if rc != 0:
            sys.exit('编译失败（退出码 %d）' % rc)
        if out:
            sftp.get(rbin, out)
            with open(out, 'rb') as f:
                print('已取回到 %s，md5 %s' % (out, hashlib.md5(f.read()).hexdigest()))
        sftp.close()
    finally:
        c.close()


if __name__ == '__main__':
    main()
