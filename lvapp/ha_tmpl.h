/* 由 tools/ha_tmpl_make.py 生成，不要手改：要改模板请改那个脚本，然后重新生成并运行
   python tools/chk_tmpl.py 校验设备实际发出的请求体。 */
#ifndef HA_TMPL_H
#define HA_TMPL_H

/* HA 模板文本（JSON 字符串的内容，不含两头的引号；里面没有双引号和反斜杠） */
#define HA_TEMPLATE "{%- set w=['climate','fan','cover','light','switch','media_player','humidifier','water_heater','vacuum','lock','button','number','select','weather']-%}{%- set ns=namespace(o=[])-%}{%- set xa=['current_temperature','target_temperature','temperature','min_temp','max_temp','hvac_mode','current_position','temperature_unit','unit_of_measurement']-%}{%-for s in states-%}{%-set d=device_id(s.entity_id)-%}{%-if s.domain in w or (s.domain=='sensor' and (s.attributes.unit_of_measurement is defined or s.attributes.device_class in ['battery','temperature','humidity']))-%}{%-set a=s.attributes-%}{%-set xn=namespace(x={})-%}{%-for k in xa-%}{%-if k in a-%}{%-set xn.x=dict(xn.x,**{k:a[k]})-%}{%-endif-%}{%-endfor-%}{%-set ns.o=ns.o+[{'e':s.entity_id,'s':s.state,'d':d if d else '','n':(device_attr(d,'name_by_user') or device_attr(d,'name')) if d else '','f':s.name,'x':xn.x}]-%}{%-endif-%}{%-endfor-%}{{ ns.o|tojson }}"

/* 发给 HA 模板接口(/api/template)的请求体：JSON 对象 {"template":"<模板文本>"} */
#define HA_REQ_BODY "{\"template\":\"" HA_TEMPLATE "\"}"

#endif
