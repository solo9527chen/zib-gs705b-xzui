# xzlv - 智伴 GS705B 小智界面（LVGL 版）
# 用法: make -j8   （在飞牛上，交叉编译到 ARMv7，静态链接）
CROSS ?= arm-linux-gnueabihf-
LVGL  ?= /tmp/lvgl

CFLAGS := -O2 -g -std=gnu11 -static -DLV_CONF_INCLUDE_SIMPLE -I. -I$(LVGL)
CFLAGS += -funwind-tables -fno-omit-frame-pointer
CFLAGS += -funwind-tables -fno-omit-frame-pointer
CFLAGS += -ffunction-sections -fdata-sections -Wall -Wno-unused-variable -Wno-sign-compare
LDFLAGS := -static -Wl,--gc-sections -lm -lpthread

BUILD := build
LV_SRCS := $(shell find $(LVGL)/src -name '*.c')
LV_OBJS := $(patsubst $(LVGL)/src/%.c,$(BUILD)/lv/%.o,$(LV_SRCS))
APP_OBJS := $(BUILD)/xzlv.o $(BUILD)/xz_ha.o

all: $(BUILD)/xzlv

# 带调试信息的版本留在 build/ 里给 addr2line 用；设备上用 strip 过的 xzlv.stripped
$(BUILD)/xzlv: $(APP_OBJS) $(LV_OBJS)
	$(CROSS)gcc -o $@ $^ $(LDFLAGS)
	$(CROSS)strip -o $(BUILD)/xzlv.stripped $@
	@ls -l $(BUILD)/xzlv.stripped

# lv_conf.h 变了就全部重编
$(BUILD)/lv/%.o: $(LVGL)/src/%.c $(BUILD)/lv_conf.h
	@mkdir -p $(dir $@)
	$(CROSS)gcc $(CFLAGS) -c -o $@ $<

$(BUILD)/xzlv.o: xzlv.c xz_ha.h ha_tmpl.h $(BUILD)/lv_conf.h
	@mkdir -p $(BUILD)
	$(CROSS)gcc $(CFLAGS) -c -o $@ $<

$(BUILD)/xz_ha.o: xz_ha.c xz_ha.h ha_tmpl.h ha_config.h $(BUILD)/lv_conf.h
	@mkdir -p $(BUILD)
	$(CROSS)gcc $(CFLAGS) -c -o $@ $<

$(BUILD)/lv_conf.h: lv_conf.h
	@mkdir -p $(BUILD)
	cp lv_conf.h $@

# lv_conf.h 是生成文件，只生成一次。改了配置就删掉它再 make
lv_conf.h: gen_conf.py
	python3 gen_conf.py $(LVGL)/lv_conf_template.h $@

.PHONY: clean
clean:
	rm -rf $(BUILD)
