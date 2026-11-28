# 第三方许可证（THIRD-PARTY NOTICES）

fastdownloader 自身以 **GPL-3.0** 发布（见 `LICENSE`）。运行、构建过程中使用以下第三方组件，
许可证全文归档在 `LICENSES/`。

## 运行期依赖

| 组件 | 版本 | 许可证 | 用途 |
|---|---|---|---|
| PyQt5 | ≥5.15 | **GPL-3.0**（或商业授权） | 图形界面 |
| curl_cffi | ≥0.15 | MIT | HTTP 客户端 |
| pycryptodome | ≥3.20 | BSD-2-Clause + 公共领域 | 加密与校验 |
| playwright | ≥1.48 | Apache-2.0 | 浏览器自动化 |
| pywin32 | ≥306 | PSF-2.0 | Windows 集成 |

## 构建期依赖

| 组件 | 版本 | 许可证 | 用途 |
|---|---|---|---|
| Nuitka | ≥2.0 | AGPL-3.0 | 打包 |

## 许可证兼容性

本项目整体采用 **GPL-3.0**，与下列许可证均兼容：

- MIT（curl_cffi）：MIT 允许再许可为 GPL；
- BSD-2-Clause（pycryptodome）：允许再许可；
- Apache-2.0（playwright）：GPL-3.0 与 Apache-2.0 兼容；
- PSF-2.0（pywin32）：GPL 兼容；
- GPL-3.0（PyQt5）：与本项目一致。

**PyQt5 是本项目选择 GPL-3.0 的直接原因。** 若希望改用非 GPL 许可证，需要：

1. 换用 PySide6（LGPL-3.0），本项目可继续保持宽松许可证；或
2. 向 Riverbank 购买 PyQt5 商业授权。

## 分发义务（GPL-3.0）

对外发布二进制时，需要同时满足：

1. 随分发物提供**完整对应源码**（含你做的修改）；
2. 保留所有版权声明与 `LICENSE`、本文件、`LICENSES/`；
3. 不得对 GPL-3.0 赋予的权利附加额外限制；
4. 若修改了 PyQt5 等 GPL 组件，需按 GPL-3.0 提供修改后的源码。

## 其他说明

- **Nuitka（AGPL-3.0）**：约束的是编译器本身，不改变被编译程序的许可证。
- 本项目不随仓库分发上述组件的源码或二进制。
- **历史版本**：本次变更之前的发布物仍按其当时的 MIT 许可证授权，许可证变更不追溯。
