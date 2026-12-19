"""生成给 Home Assistant 模板接口用的请求体（ha_tmpl.json，curl 测试用），以及设备代码用的
C 头文件 lvapp/ha_tmpl.h。两者出自同一份模板，保证电脑上测试的和设备上发的一致。只写本地文件，不联网。

模板做的事：只输出我们关心的实体，每个实体带上 状态、所属设备 id、设备名、显示名、界面用得到的几个属性。
这样设备端一次请求就能拿到"状态 + 归属"两部分，不用再解析整份 /api/states（米家接入后超过 100KB）。

属性只带白名单里的键（xz_ha.c 的 json_get 实际读取的那几个），不能整个 s.attributes | tojson：
HA 的 tojson 不认 datetime，只要有实体的属性里带 datetime（2026-12-19 实测是 media_player），
整个请求就 400 "Object of type datetime is not JSON serializable"，设备端表现为"Home Assistant 连不上"。

生成后务必跑一次校验：python tools/chk_tmpl.py （用 C 预处理器展开设备实际发出的请求体）"""
import json
import os

T = (
    "{%- set w=['climate','fan','cover','light','switch','media_player','humidifier','water_heater','vacuum','lock','button','number','select','weather']-%}"
    "{%- set ns=namespace(o=[])-%}"
    "{%- set xa=['current_temperature','target_temperature','temperature','min_temp','max_temp',"
    "'hvac_mode','current_position','temperature_unit','unit_of_measurement']-%}"
    "{%-for s in states-%}{%-set d=device_id(s.entity_id)-%}"
    "{%-if s.domain in w or (s.domain=='sensor' and (s.attributes.unit_of_measurement is defined or s.attributes.device_class in ['battery','temperature','humidity']))-%}"
    "{%-set a=s.attributes-%}{%-set xn=namespace(x={})-%}"
    "{%-for k in xa-%}{%-if k in a-%}{%-set xn.x=dict(xn.x,**{k:a[k]})-%}{%-endif-%}{%-endfor-%}"
    "{%-set ns.o=ns.o+[{'e':s.entity_id,'s':s.state,'d':d if d else '',"
    "'n':(device_attr(d,'name_by_user') or device_attr(d,'name')) if d else '',"
    "'f':s.name,'x':xn.x}]-%}"
    "{%-endif-%}{%-endfor-%}"
    "{{ ns.o|tojson }}"
)
assert '\\' not in T and '"' not in T, '模板里出现双引号或反斜杠时，下面的 C 字面量拼接要重新考虑'
assert T.isascii(), '模板里出现非 ASCII 字符时，C 字面量的编码需要确认（设备按 UTF-8 处理）'

here = os.path.dirname(os.path.abspath(__file__))
root = os.path.dirname(here)

# 1) curl 测试用的请求体：标准 JSON
body = json.dumps({"template": T}, ensure_ascii=True)
open(os.path.join(root, 'ha_tmpl.json'), 'w', encoding='utf-8', newline='\n').write(body)

# 2) 设备用的 C 头文件。
#    HA_TEMPLATE 是"JSON 字符串的内容"（不含两头引号），模板本身没有引号和反斜杠，
#    所以它就是原样文本；放进请求体时两头各加一个转义的双引号即可。
tmpl_content = json.dumps(T, ensure_ascii=True)[1:-1]
assert tmpl_content == T
hdr = (
    '/* 由 tools/ha_tmpl_make.py 生成，不要手改：要改模板请改那个脚本，然后重新生成并运行\n'
    '   python tools/chk_tmpl.py 校验设备实际发出的请求体。 */\n'
    '#ifndef HA_TMPL_H\n#define HA_TMPL_H\n\n'
    '/* HA 模板文本（JSON 字符串的内容，不含两头的引号；里面没有双引号和反斜杠） */\n'
    '#define HA_TEMPLATE "' + T + '"\n\n'
    '/* 发给 HA 模板接口(/api/template)的请求体：JSON 对象 {"template":"<模板文本>"} */\n'
    '#define HA_REQ_BODY "{\\"template\\":\\"" HA_TEMPLATE "\\"}"\n\n'
    '#endif\n'
)
open(os.path.join(root, 'lvapp', 'ha_tmpl.h'), 'w', encoding='utf-8', newline='\n').write(hdr)
print('ha_tmpl.json :', len(body), 'bytes')
print('ha_tmpl.h    :', len(hdr), 'bytes')
