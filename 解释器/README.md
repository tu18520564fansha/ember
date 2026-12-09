# 解释器

本目录只包含 C 版解释器。它是语言运行时，也是自绘浏览器和终端界面；没有
Python、Rust、Swift 等第二实现。

```text
C版/
  源码/ember.c       单文件 C11 实现
  可执行/ember       通用二进制（arm64 + x86_64）
```

## 运行

```bash
./解释器/C版/可执行/ember              # REPL
./解释器/C版/可执行/ember run 文件.emb
./解释器/C版/可执行/ember eval '表示 (文字列 (6 * 7))'
./解释器/C版/可执行/ember browser 程序.emb --dump
./解释器/C版/可执行/ember selftest
```

命令行参数、构建和打包见[构建与测试](../文档/05-构建与测试.md)。

## 源码结构

`C版/源码/ember.c` 从上到下分为：

- 工具与 arena；
- UTF-8 / 词法；
- AST / 递归下降语法；
- 值、环境、求值器；
- 内建函数与序列化；
- Ember Browser（测量、绘制、命中、窗口）；
- 终端界面与 HTTP；
- 命令行、REPL、自检。

`C版/README.md` 有更细的导航。
