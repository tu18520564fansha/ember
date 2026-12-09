# C 版

Ember 的完整实现是一个 C11 翻译单元：

```text
源码/ember.c
可执行/ember
```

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

## 源码导航

| 区域 | 内容 |
|---|---|
| `Arena` | 一次求值的内存池 |
| `Lexer` | UTF-8 标识符、数字、字符串、注释、关键字 |
| `AST` / `Parser` | 表达式、模式、绑定、场景 |
| `Runtime values` | 值表示、环境、显示 |
| `Evaluator` | 闭包、递归、模式匹配、内建分派 |
| `Ember Browser` | 场景、布局、绘制、命中、窗口 |
| `Terminal grid` | `ember ui` 的 ANSI 终端界面 |
| `HTTP` | `ember serve` 的本机接口 |
| `Command line` | CLI、REPL、自检 |

## 自检

```bash
./解释器/C版/可执行/ember selftest
```

覆盖语言求值、错误、存档回读、20 个页面和 PNG 输出。
