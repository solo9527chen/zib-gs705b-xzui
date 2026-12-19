"""校验设备实际发出的请求体：让 C 预处理器把 xz_ha.c 里的 REQ_BODY 宏展开成字符串，
再做严格 JSON 解析，并和 curl 验证过的模板对比。只读本地文件，不联网。
用法: python tools/chk_tmpl.py   （需要本机有 gcc；可用环境变量 CC 指定路径）"""
import json
import os
import re
import subprocess
import sys

root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
lv = os.path.join(root, 'lvapp')
tmp = os.path.join(root, '_reqbody_probe.c')
open(tmp, 'w', encoding='utf-8', newline='\n').write(
    '#include "xz_ha.h"\n#include "ha_tmpl.h"\n'
    'const char XZREQBODYPROBE[] = HA_REQ_BODY;\n')
cc = os.environ.get('CC', 'gcc')
r = subprocess.run([cc, '-E', '-P', '-I', lv, tmp], capture_output=True)
out = r.stdout.decode('utf-8', 'replace')
err = r.stderr.decode('utf-8', 'replace')
os.remove(tmp)
if r.returncode != 0:
    print('预处理失败:', err[-600:])
    sys.exit(1)

line = next((ln for ln in out.splitlines() if 'XZREQBODYPROBE' in ln), None)
if not line:
    print('预处理结果里找不到探针:', out[-300:])
    sys.exit(1)
lits = re.findall(r'"((?:[^"\\]|\\.)*)"', line)
body = ''.join(json.loads('"' + q + '"') for q in lits)   # json.loads 负责反转义
print('相邻字面量片段数(应为 3):', len(lits))
print('请求体长度:', len(body), ' 开头:', body[:36], ' 结尾:', body[-12:])
try:
    j = json.loads(body)
except Exception as e:
    print('设备请求体 JSON 解析失败:', e)
    sys.exit(1)
good = json.load(open(os.path.join(root, 'ha_tmpl.json'), encoding='utf-8'))['template']
same = j.get('template') == good
print('设备请求体严格 JSON 解析: OK')
print('模板与 curl 验证过的相同:', same)
sys.exit(0 if same else 1)
