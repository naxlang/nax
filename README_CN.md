<p align="center"><img src="nls/assets/nax-lang-icon.svg" width="120" alt="Nax logo"></p>

<h1 align="center">Nax 编程语言</h1>

<p align="center">
  通用系统型编程语言与编译器，期望用<strong>简洁优雅</strong>的方式构建高性能、安全可靠、跨平台软件。
</p>

<p align="center">
  <a href="https://naxlang.org/cn">官网</a> ·
  <a href="https://naxlang.org/cn/docs/get-started">快速开始</a> ·
  <a href="https://naxlang.org/cn/docs/x-syntax">X 模式语法</a> ·
  <a href="https://naxlang.org/cn/docs/syntax">N 模式语法</a> ·
  <a href="https://naxlang.org/cn/playground">Playground</a> ·
  <a href="README.md">English</a>
</p>

<p align="center">
  <a href="https://github.com/naxlang/nax/releases"><picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/github/release/naxlang/nax.svg?variant=ghost&amp;font=geist-mono&amp;mode=dark&amp;label=RELEASE&amp;logo=lu:Tag&amp;valueColor=60A5FA"><img alt="Release" src="https://shieldcn.dev/github/release/naxlang/nax.svg?variant=ghost&amp;font=geist-mono&amp;mode=light&amp;label=RELEASE&amp;logo=lu:Tag&amp;valueColor=2563EB"></picture></a>
  <a href="https://github.com/naxlang/nax/actions/workflows/test.yml"><picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/github/ci/naxlang/nax.svg?variant=ghost&amp;font=geist-mono&amp;mode=dark&amp;label=TEST&amp;workflow=test.yml&amp;branch=master&amp;valueColor=4ADE80"><img alt="Test" src="https://shieldcn.dev/github/ci/naxlang/nax.svg?variant=ghost&amp;font=geist-mono&amp;mode=light&amp;label=TEST&amp;workflow=test.yml&amp;branch=master&amp;valueColor=16A34A"></picture></a>
  <a href="https://github.com/naxlang/nax"><picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/github/stars/naxlang/nax.svg?variant=ghost&amp;font=geist-mono&amp;mode=dark&amp;label=STARS&amp;logo=lu:Star&amp;valueColor=FB923C"><img alt="Stars" src="https://shieldcn.dev/github/stars/naxlang/nax.svg?variant=ghost&amp;font=geist-mono&amp;mode=light&amp;label=STARS&amp;logo=lu:Star&amp;valueColor=EA580C"></picture></a>
  <a href="#许可证"><picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/badge/LICENSE-Apache--2.0.svg?variant=ghost&amp;font=geist-mono&amp;mode=dark&amp;logo=lu:Scale"><img alt="License: Apache-2.0" src="https://shieldcn.dev/badge/LICENSE-Apache--2.0.svg?variant=ghost&amp;font=geist-mono&amp;mode=light&amp;logo=lu:Scale"></picture></a>
  <br>
  <a href="#安装"><picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/badge/macOS.svg?variant=ghost&amp;font=geist-mono&amp;mode=dark&amp;logo=apple"><img alt="macOS" src="https://shieldcn.dev/badge/macOS.svg?variant=ghost&amp;font=geist-mono&amp;mode=light&amp;logo=apple"></picture></a>
  <a href="#安装"><picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/badge/Linux.svg?variant=ghost&amp;font=geist-mono&amp;mode=dark&amp;logo=linux"><img alt="Linux" src="https://shieldcn.dev/badge/Linux.svg?variant=ghost&amp;font=geist-mono&amp;mode=light&amp;logo=linux"></picture></a>
  <a href="#安装"><picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/badge/Windows.svg?variant=ghost&amp;font=geist-mono&amp;mode=dark&amp;logo=lu:Grid2X2"><img alt="Windows" src="https://shieldcn.dev/badge/Windows.svg?variant=ghost&amp;font=geist-mono&amp;mode=light&amp;logo=lu:Grid2X2"></picture></a>
  <a href="#安装"><picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/badge/arm64.svg?variant=ghost&amp;font=geist-mono&amp;mode=dark&amp;logo=lu:Cpu"><img alt="arm64" src="https://shieldcn.dev/badge/arm64.svg?variant=ghost&amp;font=geist-mono&amp;mode=light&amp;logo=lu:Cpu"></picture></a>
  <a href="#安装"><picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/badge/amd64.svg?variant=ghost&amp;font=geist-mono&amp;mode=dark&amp;logo=lu:Cpu"><img alt="amd64" src="https://shieldcn.dev/badge/amd64.svg?variant=ghost&amp;font=geist-mono&amp;mode=light&amp;logo=lu:Cpu"></picture></a>
  <a href="#安装"><picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/badge/riscv64.svg?variant=ghost&amp;font=geist-mono&amp;mode=dark&amp;logo=lu:Cpu"><img alt="riscv64" src="https://shieldcn.dev/badge/riscv64.svg?variant=ghost&amp;font=geist-mono&amp;mode=light&amp;logo=lu:Cpu"></picture></a>
</p>

## 基准测试

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/benchmark-cn-dark.svg">
  <img src="docs/images/benchmark-cn-light.svg" width="100%" alt="Nax 与 Rust、C、Go、Node.js 的性能对比">
</picture>

<sub>测试环境：Apple M4。数据来源：<a href="https://github.com/weiwenhao/nacoo/tree/main/benchmark">Nacoo</a>、<a href="https://github.com/weiwenhao/cpui-x/tree/main/benchmark">CPUI-X</a>、<a href="https://github.com/nature-lang/benchmark">benchmark</a></sub>

## 代码示例

### X 模式

```js
// main.x
asm mul(ptr<f32> a, ptr<f32> b, i64 n) {
loop:
    f32x16 x = VLD [a]
    f32x16 y = VLD [b]
    x = VMUL x, y
    [a] = VST x
    a = ADD a, 64
    b = ADD b, 64
    n = SUB n, 16
    BGT n, 0, loop
    RET
}
```

### N 模式

```js
// main.n
import http

fn main() {
    var app = http.server()

    app.get('/', fn(http.request_t req, ref<http.response_t> res):void! {
        res.send('hello nax')
    })

    app.listen(8888)
}
```

## 特性

- 通过文件后缀选择运行模式：`.n` 使用 GC 与共享栈协程，`.x` 不使用 GC 与 runtime，通过分配器显式管理内存，两种模块支持互调
- 可移植、可维护、可扩展的汇编，支持变量与寄存器混用、最高 512 位 SIMD，并可通过 `inst` 按 CPU 架构自定义机器指令
- 直接编译为目标平台机器码，不依赖 LLVM，内置汇编器、链接器与各平台 sysroot，支持跨平台交叉编译
- 内置并发原语 `go`、`future`、`channel`、`select`，基于共享栈协程与 libuv 网络 IO，每秒可完成数百万次协程切换
- 高性能 GC 与内存分配器，STW 极短；遵循系统 ABI，零性能损耗调用 C 函数
- 编译期卫生宏，宏体可在编译期作为代码执行
- 轻量简洁的语法与完善的类型系统，支持 generics、enum、tagged union、interface、nullable(`?`)，以 `errdef` 和 `catch` 处理错误
- `test` 为一等公民，支持在源码文件中直接编写测试，自带包管理 `npkg`

## 项目

- [Nacoo](https://github.com/weiwenhao/nacoo)：基于 CPUI-X 的 macOS 原生启动器，程序体积 3.7 MB，运行内存 11.8 MB，全量编译 1.1 s
- [CPUI-X](https://github.com/weiwenhao/cpui-x)：纯 CPU 绘制的跨平台原生桌面 UI 库，46 个界面平均 20,200 FPS
- [Llama.n](https://github.com/weiwenhao/llama.n)：Llama 2 模型推理实现

## 安装

```sh
curl -fsSL https://raw.githubusercontent.com/naxlang/nax/master/INSTALL.sh | bash
```

安装包可在 [Releases](https://github.com/naxlang/nax/releases) 下载，安装步骤见[快速开始](https://naxlang.org/cn/docs/get-started)。

## 文档

- [快速开始](https://naxlang.org/cn/docs/get-started)
- [X 模式语法](https://naxlang.org/cn/docs/x-syntax)
- [N 模式语法](https://naxlang.org/cn/docs/syntax)
- [标准库文档](https://naxlang.org/cn/stds/co)
- [Playground](https://naxlang.org/cn/playground)
- [语法示例](https://github.com/naxlang/nax/tree/master/tests/features/cases)
- [从源码构建](DEVELOPMENT.md)

## 许可证

编译器和 runtime 使用 [Apache License 2.0](LICENSE-APACHE)，标准库等 Nax 源码文件使用 [MIT License](LICENSE-MIT)。

Nax 原名 Nature。
