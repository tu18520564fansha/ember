# Ember

Ember 是一门声明式语言：同一份 `.emb` 源码既描述数据与规则，也描述由元组组成的
界面树。随语言发布的 Ember Browser 直接测量和绘制这棵树，不生成 HTML、CSS 或
JavaScript，也不使用 WebView。

解释器、场景求值、布局、绘制、窗口和自检都在一个 C11 翻译单元里，运行时没有
Node、Python、Rust、Swift 或数据库依赖。

![首页总览](文档/图片/首页总览.png)

## 特性

- **小而完整的语言**：整数/小数/字符串/布尔/单位/列表/元组/闭包，模式匹配、
  守卫、柯里化、递归、40 个内建。
- **界面即数据**：`頁`、`枠`、`表`、`折`、`環`、`釦` 等只是返回元组的普通函数。
- **自绘浏览器**：Core Graphics 画布 + Core Text 排版，命中测试、滚动、输入浮层
  都在同一窗口内完成。
- **可读存档**：`保存` / `読込` 使用 Ember 字面量，浮点写成无指数定点形式。
- **纯 C 自检**：`ember selftest` 覆盖语言、页面和 PNG，不依赖测试框架。

## 目录

```text
ember/
  README.md
  LICENSE
  文档/
    01-快速开始.md
    02-语言教程.md
    03-语法参考.md
    04-界面与浏览器.md
    05-构建与测试.md
    06-设计说明.md
    07-测试与验证.md
    图片/
  解释器/
    C版/
      源码/ember.c
      可执行/ember
  浏览器/
    Ember Browser.app
    源码/ember.c -> 解释器/C版/源码/ember.c
  示例/
    01-你好.emb
    02-模式匹配.emb
    03-递归.emb
    04-闭包.emb
    狗狗生活健康助手系统/
```

解释器和浏览器共享同一个翻译单元：`解释器/C版/源码/ember.c` 中的 `br_*`
部分是浏览器实现，`浏览器/源码/ember.c` 是指向它的符号链接。

## 快速开始

```bash
# 解释器
./解释器/C版/可执行/ember
./解释器/C版/可执行/ember run 示例/01-你好.emb

# 文本帧
./解释器/C版/可执行/ember browser 示例/狗狗生活健康助手系统/app.emb --dump

# 图形界面
open "浏览器/Ember Browser.app"
```

REPL：

```text
ember> 束縛 x = 6
ember> 束縛 平方 n = n * n
ember> 平方 x
=> 36
```

`ember` 无参进入 REPL，支持多行续行、跨行保留绑定和
`:help` / `:load` / `:env` / `:reset` / `:quit`。交互式 REPL 需要从终端启动；
双击交互入口是 `.app`。

## 示例程序

`示例/狗狗生活健康助手系统/` 是 20 个模块的完整程序：狗狗档案、喂养、体重、
健康日记、疫苗、驱虫、用药、运动、美容、训练、提醒、食物安全、疾病百科、
相册、花费、就医、健康报告、数据管理和账号设置。

- 数据、规则、页面树、命令和存档格式都在 `app.emb` 里；
- 首次运行使用内置示例数据，交互后写入 `shuJu/狗狗状態.emb`；
- 删除存档即可回到初始状态；
- 不联网、不使用数据库。

## 文档

| 文档 | 内容 |
|---|---|
| [快速开始](文档/01-快速开始.md) | 运行、REPL、命令行、图形界面 |
| [语言教程](文档/02-语言教程.md) | 从值、函数、模式匹配学到界面 |
| [语法参考](文档/03-语法参考.md) | 完整词法、语法、求值、内建、错误 |
| [界面与浏览器](文档/04-界面与浏览器.md) | 场景协议、18 个界面描述子、渲染 |
| [构建与测试](文档/05-构建与测试.md) | clang 构建、`.app` 打包、自检 |
| [设计说明](文档/06-设计说明.md) | 单文件架构、求值模型、渲染管线 |
| [测试与验证](文档/07-测试与验证.md) | 交互测试记录与边界 |

## 构建

```bash
clang -std=c11 -O2 -Wall -Wextra -Wpedantic \
  -mmacosx-version-min=13.0 \
  -arch arm64 -arch x86_64 \
  解释器/C版/源码/ember.c \
  -o 解释器/C版/可执行/ember \
  -framework Cocoa -framework CoreText -framework CoreGraphics \
  -framework ImageIO -framework CoreFoundation
```

要求 macOS 13.0+ 与 Xcode Command Line Tools。没有 Makefile、包管理器或启动
脚本参与运行。

## 自检

```bash
./解释器/C版/可执行/ember selftest
# 55 passed, 0 failed
```

## 平台与边界

- 只在 macOS 上构建；窗口依赖 Cocoa / Core Graphics / Core Text。
- 文本输入支持 ASCII 与剪贴板粘贴，没有完整输入法候选窗。
- 表格不支持排序、行内编辑和分页。
- 没有模块系统、自定义代数数据类型、异常、线程或网络同步。

## 许可证

MIT，见 [LICENSE](LICENSE)。
