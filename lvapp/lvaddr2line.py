"""用编译机上带调试信息的 build/xzlv，把崩溃调用栈地址对回源码行。
用法: python lvaddr2line.py 0x1234 0x5678 ...
环境变量 FNOS_HOST、FNOS_PW 必须设置（编译机的地址和 SSH 密码），FNOS_USER 可选。"""
import os, shlex, sys, paramiko

HOST = os.environ.get('FNOS_HOST', '')
USER = os.environ.get('FNOS_USER', os.getlogin() if hasattr(os, 'getlogin') else '')
PW = os.environ.get('FNOS_PW')

if not HOST or not PW:
    sys.exit('请先设置环境变量 FNOS_HOST 和 FNOS_PW（编译机的地址和 SSH 密码）')

addrs = [a for a in sys.argv[1:] if a.startswith('0x')]
if not addrs:
    sys.exit('no addresses')
c = paramiko.SSHClient()
c.set_missing_host_key_policy(paramiko.AutoAddPolicy())
c.connect(HOST, username=USER, password=PW, timeout=20, banner_timeout=20, auth_timeout=20)
cmd = 'cd /tmp/lvapp && arm-linux-gnueabihf-addr2line -f -e build/xzlv ' + ' '.join(addrs)
stdin, stdout, stderr = c.exec_command("sh -c " + shlex.quote(cmd), timeout=60)
print(stdout.read().decode('utf-8', 'replace')[-5000:])
c.close()
