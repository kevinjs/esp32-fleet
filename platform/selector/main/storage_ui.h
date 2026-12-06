/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

/*
 * 存储详情页（设置 →「存储」点进来的那一页）
 *
 * 只读页面：显示镜像库总量/已用/剩余，并列出每个已安装 app 的
 * 名称、版本、占用空间；字库等非 app 文件合并成「其它」一行。
 */
#pragma once

/** @brief 打开存储页（首次调用时建页，之后只刷新数据并置顶） */
void storage_ui_open(void);
