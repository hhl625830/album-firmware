/**
 * default_photo.h — 未绑定时的默认展示图（IMG_3162 雪景马，800×480 RGB565）
 *
 * 像素数据本身仍留在 default_photo.c 的静态常量里（768KB，进 flash），
 * 这里只暴露只读描述符访问器，避免其它文件直接引用 static 变量。
 */
#pragma once

#include "lvgl.h"

/**
 * 返回默认图的只读描述符。生命周期为整个固件运行期，
 * LVGL 可以长期持有其中的 data 指针。
 */
const lv_img_dsc_t *default_photo_image(void);
