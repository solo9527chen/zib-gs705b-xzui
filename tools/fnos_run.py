# -*- coding: utf-8 -*-
"""在一台 Linux 机器（默认飞牛）上用一次 SSH 连接执行多条命令，或者收发文件。
密码只从环境变量 FNOS_PW 读取，不写在文件里。可选 FNOS_HOST（默认 192.168.1.25）、FNOS_USER（默认 solo）。

用法:
    python tools/fnos_run.py "命令1" "命令2" ...            依次执行，打印每条的输出
    python tools/fnos_run.py --sudo "命令"                 用 sudo 执行一条命令（改系统服务时用）
    python tools/fnos_run.py --get <远端路径> <本地路径>
    python tools/fnos_run.py --put <本地路径> <远端路径>
飞牛有登录保护，短时间内连接多次会被拒绝，所以把要做的事放进同一次调用里。"""
import os, sys
import paramiko

HOST = os.environ.get('FNOS_HOST', '192.168.1.25')
USER = os.environ.get('FNOS_USER', 'solo')


def connect():
    pw = os.environ.get('FNOS_PW')
    if not pw:
        sys.exit('请先设置环境变量 FNOS_PW（飞牛的 SSH 密码）')
    c = paramiko.SSHClient()
    c.set_missing_host_key_policy(paramiko.AutoAddPolicy())
    c.connect(HOST, username=USER, password=pw, timeout=15, look_for_keys=False, allow_agent=False)
    return c


def run(c, cmd, timeout=120):
    _, out, err = c.exec_command(cmd, timeout=timeout)
    o = out.read().decode('utf-8', 'replace')
    e = err.read().decode('utf-8', 'replace')
    rc = out.channel.recv_exit_status()
    return rc, o, e


def sudo(c, cmd, timeout=180):
    """用 sudo 执行一条命令（需要管理员权限的操作，例如改系统服务）。密码不会出现在输出里。"""
    import shlex, time
    pw = os.environ['FNOS_PW']
    chan = c.get_transport().open_session()
    chan.get_pty()                              # sudo 只在终端里读密码
    chan.settimeout(timeout)
    chan.exec_command("sudo -S -p '' sh -c %s" % shlex.quote(cmd))
    time.sleep(1.0)                             # 等 sudo 开始读密码再发送，避免密码被终端回显
    chan.sendall((pw + '\n').encode())
    buf = b''
    t0 = time.time()
    while True:
        if chan.recv_ready():
            buf += chan.recv(65536)
        elif chan.exit_status_ready():
            break
        if time.time() - t0 > timeout:
            break
        time.sleep(0.1)
    rc = chan.recv_exit_status() if chan.exit_status_ready() else -1
    chan.close()
    return rc, buf.decode('utf-8', 'replace').replace(pw, '***').replace('\r\n', '\n')


if __name__ == '__main__':
    a = sys.argv[1:]
    c = connect()
    try:
            sftp = None
            i = 0
            while i < len(a):
                if a[i] in ('--get', '--put'):
                    if sftp is None: sftp = c.open_sftp()
                    if a[i] == '--get': sftp.get(a[i + 1], a[i + 2])
                    else: sftp.put(a[i + 1], a[i + 2])
                    print('%s %s -> %s 完成' % (a[i], a[i + 1], a[i + 2]))
                    i += 3
                    continue
                if a[i] in ('--sudo', '--sudo-file'):     # --sudo-file <本地脚本>: 用 sudo 执行脚本文件里的命令
                    cmd = a[i + 1] if a[i] == '--sudo' else open(a[i + 1], encoding='utf-8').read().replace('\r', '')
                    rc, o = sudo(c, cmd)
                    print('$ [sudo] %s\n%s' % (cmd.replace('\n', '; ')[:300], o.rstrip()))
                    if rc: print('[退出码 %d]' % rc)
                    i += 2
                    continue
                rc, o, e = run(c, a[i])
                print('$ %s\n%s' % (a[i], o.rstrip()))
                if e.strip(): print('[stderr] ' + e.strip())
                if rc: print('[退出码 %d]' % rc)
                i += 1
            if sftp: sftp.close()
    finally:
        c.close()
