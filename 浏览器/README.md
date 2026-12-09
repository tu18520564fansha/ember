# Ember Browser

`Ember Browser.app` 是这门语言的专用浏览器：它求值场景函数，把返回的界面元组
测量、绘制到一块 Core Graphics 画布，并在同一窗口里处理菜单、按钮、滚动和
输入浮层。

- 不支持 HTML/CSS/JS，不嵌入 WebView，不生成网页文件。
- 窗口是 `NSWindow`，内容视图只有一个自定义 `NSView`；每个圆角、阴影、表格行、
  折线、环形图、文字和光标都由 Ember Browser 画出。
- 字体、间距、圆角、颜色是 C 常量；文字用 Core Text 测量和绘制。

## 运行

```bash
open "浏览器/Ember Browser.app"
```

或从命令行指定程序：

```bash
./解释器/C版/可执行/ember browser 示例/狗狗生活健康助手系统/app.emb
```

## 源码

浏览器与解释器共用 `解释器/C版/源码/ember.c`。`源码/ember.c` 是指向该文件的
符号链接。相关区域：

| 区域 | 内容 |
|---|---|
| `br_measure_node` | 递归测量界面树高度 |
| `br_draw_node` | 分派并绘制各标签 |
| `br_draw_line_chart` / `br_draw_bar` | 折线图、柱状图 |
| `br_draw_ring` / `br_draw_progress` | 环形图、进度条 |
| `br_hit` / `BrHit` | 命中矩形 |
| `br_render` | 一帧的完整绘制 |
| `br_native` | 窗口、事件循环、鼠标/键盘/滚轮 |
| `br_shot` | 离屏 PNG |

## 事件

- 单击侧栏或按钮：`br_view_mouse_down` → 命中表 → `["頁", N]` 等命令。
- 滚轮：`br_view_scroll` 调整绘制偏移。
- 键盘：`br_view_key` 处理输入浮层、回车、Esc、⌘V、⌘Q。
- 关闭窗口即退出进程。

应用没有回调和隐式全局状态；命令值交给程序自己的 `操作` 函数。
