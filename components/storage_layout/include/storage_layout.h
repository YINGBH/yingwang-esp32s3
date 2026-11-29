/*
 * storage 分区布局（分区内偏移，唯一权威定义）
 *
 * partitions.csv 里 storage 分区是 0xC10000 起、0x3E0000 字节。
 * 这块 flash 被四个模块瓜分，以前每个模块各写各的宏，
 * 结果背景图槽 1 和 flash 日志环完全重叠、互相擦除（踩过大坑）。
 * 现在集中在这里定义，各模块 include 本头文件，并用 _Static_assert 兜底。
 *
 *   偏移          大小        用途
 *   0x000000      ~0x5D890    验证码量化模型 model_q.bin
 *   0x060000      0x20000     背景图槽 0（头部 4KB + 像素 115200 字节）
 *   0x080000      0x20000     背景图槽 1
 *   0x0A0000      0x340000    flash 日志环（832 页 × 4KB）
 *   0x3E0000      ───         分区末尾
 *
 * 注意：audio_in 的"录音"写到调用方给的 RAM 缓冲，从不占这个分区，
 * 旧注释里"0x80000 是录音区"早就过时了，别再照着改。
 */
#ifndef _STORAGE_LAYOUT_H_
#define _STORAGE_LAYOUT_H_

#include <stdint.h>

#define STORAGE_SIZE            0x3E0000u   /* storage 分区总大小 */

#define STORAGE_MODEL_BASE      0x000000u
#define STORAGE_MODEL_MAX       0x05D890u   /* model_q.bin 实测上限，仅作文档参考 */

#define STORAGE_BG_BASE         0x060000u
#define STORAGE_BG_SLOT_SIZE    0x020000u
#define STORAGE_BG_SLOTS        2
#define STORAGE_BG_END          (STORAGE_BG_BASE + STORAGE_BG_SLOT_SIZE * STORAGE_BG_SLOTS)

#define STORAGE_LOG_BASE        STORAGE_BG_END  /* 0x0A0000，紧跟背景图之后 */
#define STORAGE_LOG_PAGE_SIZE   0x001000u
#define STORAGE_LOG_PAGES       ((STORAGE_SIZE - STORAGE_LOG_BASE) / STORAGE_LOG_PAGE_SIZE)  /* 832 */

/* 编译期保证：日志环不越出分区、不压到背景图、背景图不压到模型区 */
_Static_assert(STORAGE_BG_END <= STORAGE_SIZE, "背景图区超出 storage 分区");
_Static_assert(STORAGE_LOG_BASE >= STORAGE_BG_END, "日志环与背景图重叠");
_Static_assert(STORAGE_LOG_BASE + STORAGE_LOG_PAGES * STORAGE_LOG_PAGE_SIZE <= STORAGE_SIZE,
               "日志环超出 storage 分区");
_Static_assert(STORAGE_BG_BASE >= STORAGE_MODEL_MAX, "背景图压到验证码模型");

#endif /* _STORAGE_LAYOUT_H_ */
