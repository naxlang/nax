<p align="center"><img src="nls/assets/nax-lang-icon.svg" width="120" alt="Nax logo"></p>

<h1 align="center">Nax 编程语言</h1>

<p align="center">
  通用系统型编程语言与编译器，期望用<strong>简洁优雅</strong>的方式构建高性能、安全可靠、跨平台软件。
</p>

<p align="center">
  <a href="https://naxlang.org/cn">官网</a> ·
  <a href="https://naxlang.org/cn/docs/get-started">快速开始</a> ·
  <a href="https://naxlang.org/cn/docs/syntax">文档</a> ·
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

## 特性

- 轻量、简洁、一致性的语法设计，轻松掌握并快速上手使用
- 强类型、静态分析与编译、内存安全，用 errdef 与 catch 把错误当作值来处理，轻松编写安全可靠的软件
- 完善的类型系统，支持 generics、enum、tagged union、interface、nullable(?)、errable(!)
- 通过文件后缀选择运行模式，`.n` 文件使用 GC，`.x` 文件不使用 GC 和 runtime，通过分配器管理内存
- 可移植、可维护、可扩展的汇编，支持变量与寄存器混合使用，支持最高 512 位 SIMD，可按 CPU 架构自定义指令集
- 内置并发原语 go、future、channel、select，基于共享栈协程，每秒能够进行数百万次协程切换
- 高性能 GC 与内存分配器，STW 非常短暂，网络 IO 基于 libuv 实现
- 高性能 C FFI，无性能损耗调用 C 标准库函数
- 编译期卫生宏，宏体可以作为编译期代码运行
- 直接编译为目标平台的机器码，不依赖 LLVM，内置各目标平台的 sysroot，支持交叉编译，部署简单
- test 是一等公民，直接在源码文件中编写测试，自带包管理 npkg、格式化 nax fmt 和编辑器 LSP

## 基准测试

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/benchmark-cn-dark.svg">
  <img src="docs/images/benchmark-cn-light.svg" width="100%" alt="Nax 与 Rust、C、Go、Node.js 的性能对比">
</picture>

<sub>测试环境：Apple M4。数据来源：<a href="https://github.com/nature-lang/benchmark">benchmark</a>、<a href="https://github.com/weiwenhao/nacoo/tree/main/benchmark">桌面应用</a>、<a href="https://github.com/weiwenhao/cpui-x/tree/main/benchmark">UI 库</a></sub>

## 代码示例

### X 模式

```js
// main.x
import allocator.arena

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

fn main() {
    var ar = arena.init(4096)
    defer ar.deinit()

    var a = vec<f32>.alloc(ar, 1.5, 64)
    var b = vec<f32>.alloc(ar, 2.0, 64)

    mul(&a[0], &b[0], a.len())
    println(a[0], a[63])
}
```

### N 模式

```js
// main.n
import co
import http

fn load(string name):string {
    co.sleep(100)
    return name
}

fn main() {
    var app = http.server()

    app.get('/', fn(http.request_t req, ref<http.response_t> res):void! {
        var user = go load('user')
        var order = go load('order')

        res.send(user.await() + ' ' + order.await())
    })

    app.listen(8888)
}
```

## 安装

```sh
curl -fsSL https://raw.githubusercontent.com/naxlang/nax/master/INSTALL.sh | bash
```

安装包可在 [Releases](https://github.com/naxlang/nax/releases) 下载，安装步骤见[快速开始](https://naxlang.org/cn/docs/get-started)。

## 文档

- [快速开始](https://naxlang.org/cn/docs/get-started)
- [语法文档](https://naxlang.org/cn/docs/syntax)
- [标准库文档](https://naxlang.org/cn/stds/co)
- [Playground](https://naxlang.org/cn/playground)
- [语法示例](https://github.com/naxlang/nax/tree/master/tests/features/cases)
- [从源码构建](DEVELOPMENT.md)

## 许可证

编译器和 runtime 使用 [Apache License 2.0](LICENSE-APACHE)，标准库等 Nax 源码文件使用 [MIT License](LICENSE-MIT)。

Nax 原名 Nature。
