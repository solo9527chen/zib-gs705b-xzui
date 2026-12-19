#!/usr/bin/env python3
# fnos-mon.py - 飞牛系统监控微服务，纯 stdlib，输出 JSON 给 xzui 飞牛信息页
# 部署: 复制到 NAS 上，用 python3 运行即可（只依赖 Python 标准库），监听 :8091
import http.server, socketserver, json, os, time

def read_cpu():
    """返回 (总的 idle, 总的 jiffies, 各核心的 [idle, total])。"""
    with open('/proc/stat') as f:
        lines = f.read().split('\n')
    cores = []
    head = None
    for ln in lines:
        parts = ln.split()
        if not parts: continue
        if parts[0] == 'cpu':
            idle = int(parts[4])+int(parts[5]) if len(parts)>5 else int(parts[4])
            head = (idle, sum(int(x) for x in parts[1:]))
        elif parts[0].startswith('cpu') and len(parts) > 5:
            cores.append((int(parts[4])+int(parts[5]), sum(int(x) for x in parts[1:])))
        else:
            break
    return head[0], head[1], cores

_cpu_prev = None
def cpu_percent():
    """返回 (总体占用 %, 各核心占用 % 的列表)。两次调用之间的差值；第一次调用先睡 0.2 秒取一个初值。"""
    global _cpu_prev
    idle, total, cores = read_cpu()
    if _cpu_prev is None:
        _cpu_prev = (idle, total, cores); time.sleep(0.2)
        idle, total, cores = read_cpu()
    di = idle - _cpu_prev[0]; dt = total - _cpu_prev[1]
    each = []
    for (i0, t0), (i1, t1) in zip(_cpu_prev[2], cores):
        d = t1 - t0
        each.append(round(100.0*(d-(i1-i0))/d, 1) if d > 0 else 0.0)
    _cpu_prev = (idle, total, cores)
    return (round(100.0*(dt-di)/dt, 1) if dt > 0 else 0.0), each

def loadavg():
    try:
        with open('/proc/loadavg') as f: v = f.read().split()[:3]
        return [float(x) for x in v]
    except Exception: return None

def mem():
    d = {}
    with open('/proc/meminfo') as f:
        for line in f:
            k = line.split(':')[0]
            if k in ('MemTotal','MemAvailable','Cached','Buffers','SwapTotal','SwapFree'): d[k] = int(line.split()[1])
    tot = d['MemTotal']; avail = d.get('MemAvailable', 0)
    used = tot - avail
    cached = d.get('Cached', 0) + d.get('Buffers', 0)
    sw_t = d.get('SwapTotal', 0); sw_u = sw_t - d.get('SwapFree', 0)
    return (round(used/1048576,2), round(tot/1048576,2), round(100.0*used/tot,1),
            round(avail/1048576,2), round(cached/1048576,2), round(sw_u/1048576,2), round(sw_t/1048576,2))

def _dev_bytes():
    rx=tx=0
    with open('/proc/net/dev') as f:
        for line in f:
            if ':' not in line: continue
            name = line.split(':')[0].strip()
            if name in ('lo',) or name.startswith('br-') or name.startswith('veth'): continue
            vals = line.split(':')[1].split()
            rx += int(vals[0]); tx += int(vals[8])
    return rx, tx

_net_prev = None
def net_rate():
    """返回 (接收 KB/s, 发送 KB/s, 开机以来累计接收 GB, 累计发送 GB)。"""
    global _net_prev
    rx, tx = _dev_bytes()
    t = time.time()
    if _net_prev is None:
        _net_prev = (rx, tx, t); r = a = 0.0
    else:
        r0, t0, ts = _net_prev
        dt = t - ts
        r = (rx-r0)/dt/1024 if dt > 0 else 0.0
        a = (tx-t0)/dt/1024 if dt > 0 else 0.0
        _net_prev = (rx, tx, t)
    return round(r,1), round(a,1), round(rx/1024**3,2), round(tx/1024**3,2)

_disk_prev = None
def disk_rate():
    """所有物理磁盘合计的读取、写入速度（KB/s）。按两次调用之间 /proc/diskstats 的扇区数差值计算。"""
    global _disk_prev
    rd = wr = 0
    import re
    try:
        with open('/proc/diskstats') as f:
            for line in f:
                p = line.split()
                if len(p) < 11: continue
                if not re.fullmatch(r'(sd[a-z]+|nvme\d+n\d+|hd[a-z]+|vd[a-z]+|mmcblk\d+)', p[2]): continue
                rd += int(p[5]); wr += int(p[9])        # 第 6、10 列：读/写的扇区数
    except Exception: pass
    t = time.time()
    if _disk_prev is None:
        _disk_prev = (rd, wr, t); return 0.0, 0.0
    r0, w0, ts = _disk_prev
    dt = t - ts
    _disk_prev = (rd, wr, t)
    if dt <= 0: return 0.0, 0.0
    return round((rd-r0)*512/dt/1024,1), round((wr-w0)*512/dt/1024,1)

def disk():
    out=[]
    dt = disk_temps()
    for mnt in ('/vol1','/vol2','/'):
        try:
            st = os.statvfs(mnt)
            tot = st.f_blocks*st.f_frsize; free = st.f_bavail*st.f_frsize
            used = tot-free
            out.append({'mount':mnt,'total_gb':round(tot/(1024**3),1),'used_gb':round(used/(1024**3),1),
                        'pct':round(100.0*used/tot,1) if tot else 0})
        except Exception: pass
    # 盘温度附着到前几块（drivetemp 顺序与卷不完全对应，仅供展示参考）
    for i, t in enumerate(dt):
        if i < len(out): out[i]['temp'] = t
    return out

def uptime():
    with open('/proc/uptime') as f: up = float(f.readline().split()[0])
    d=int(up//86400); h=int((up%86400)//3600); m=int((up%3600)//60); s=int(up%60)
    return up, ('%d天%d时%d分' % (d,h,m)) if d else ('%d时%d分%d秒'%(h,m,s))

def temp():
    """CPU 温度：优先 x86_pkg_temp（Intel package），其次 coretemp，最后 acpitz。
    注意 acpitz 是机箱/主板温度不是 CPU，别用它当 CPU 温度。"""
    # 1) thermal zone 里名字为 x86_pkg_temp
    try:
        for z in sorted(os.listdir('/sys/class/thermal')):
            if not z.startswith('thermal_zone'): continue
            base = '/sys/class/thermal/'+z
            with open(base+'/type') as f: tname = f.read().strip()
            if 'x86_pkg_temp' in tname or 'coretemp' in tname:
                with open(base+'/temp') as f: v = int(f.read())/1000.0
                if 0 < v < 120: return round(v,1)
    except Exception: pass
    # 2) hwmon coretemp package
    try:
        for h in sorted(os.listdir('/sys/class/hwmon')):
            base = '/sys/class/hwmon/'+h
            with open(base+'/name') as f: name = f.read().strip()
            if name in ('coretemp','k10temp','zenpower'):
                with open(base+'/temp1_input') as f: v = int(f.read())/1000.0
                if 0 < v < 120: return round(v,1)
    except Exception: pass
    return None

def disk_temps():
    """每块盘的温度（drivetemp），返回列表 [temp or None]。"""
    out=[]
    try:
        for h in sorted(os.listdir('/sys/class/hwmon')):
            base = '/sys/class/hwmon/'+h
            try:
                with open(base+'/name') as f: name=f.read().strip()
            except Exception: continue
            if name=='drivetemp':
                try:
                    with open(base+'/temp1_input') as f: out.append(round(int(f.read())/1000.0,1))
                except Exception: out.append(None)
    except Exception: pass
    return out

def sysinfo():
    """系统版本和内核版本，读不到就不输出这两项。"""
    out = {}
    try:
        with open('/etc/os-release') as f:
            for line in f:
                if line.startswith('PRETTY_NAME='):
                    out['os'] = line.split('=',1)[1].strip().strip('"'); break
    except Exception: pass
    try:
        out['kernel'] = os.uname().release
        out['nproc'] = os.cpu_count()
    except Exception: pass
    return out

def gather():
    up, upstr = uptime()
    mu, mt, mp, mavail, mcached, swu, swt = mem()
    rx, tx, rx_total, tx_total = net_rate()
    cpu, cores = cpu_percent()
    drd, dwr = disk_rate()
    d = {'host':'fnos','uptime_sec':up,'uptime_str':upstr,'cpu_pct':cpu,'cpu_temp':temp(),
         'mem_used_gb':mu,'mem_total_gb':mt,'mem_pct':mp,'net_rx_kbps':rx,'net_tx_kbps':tx,'disks':disk()}
    # 下面是 2026-12-19 补充的字段（给资源监控风格的详情页用）
    la = loadavg() or [0, 0, 0]
    d.update({'cores':','.join('%.1f' % c for c in cores), 'load1':la[0], 'load5':la[1], 'load15':la[2],
              'mem_avail_gb':mavail, 'mem_cached_gb':mcached, 'swap_used_gb':swu, 'swap_total_gb':swt,
              'net_rx_total_gb':rx_total, 'net_tx_total_gb':tx_total,
              'disk_rd_kbps':drd, 'disk_wr_kbps':dwr})
    d.update(sysinfo())
    return d

class H(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path.startswith('/fnos'):
            try: body=json.dumps(gather(),ensure_ascii=False).encode()
            except Exception as e: body=json.dumps({'error':str(e)}).encode()
            self.send_response(200); self.send_header('Content-Type','application/json; charset=utf-8')
            self.send_header('Content-Length',str(len(body))); self.end_headers(); self.wfile.write(body)
        else:
            self.send_response(404); self.end_headers()
    def log_message(self,*a): pass

class Server(socketserver.ThreadingTCPServer):
    # 重启后要能立刻重新绑定端口。不设这一项的话，上一批连接的 TIME_WAIT 要一分钟左右才过期，
    # 期间服务每次启动都报 "Address already in use"（2026-12-19 重启服务时踩到）。
    allow_reuse_address = True
    daemon_threads = True

if __name__=='__main__':
    with Server(('0.0.0.0',8091),H) as s:
        print('fnos-mon on :8091'); s.serve_forever()
