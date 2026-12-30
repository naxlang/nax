<p align="center"><img src="nls/assets/nax-lang-icon.svg" width="120" alt="Nax logo"></p>

<h1 align="center">Nax 编程语言</h1>

<p align="center">
  <strong>兼具 Go 的开发效率与手写汇编的性能</strong><br>
  通用系统型编程语言，内置可移植汇编、GC 与协程，秒级编译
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

- **可移植汇编**：同一份汇编源码可构建 arm64 与 amd64，支持类型化变量、自动寄存器分配和最高 512 位 SIMD，可通过 `inst` 自定义机器指令
- **双运行模式**：X 模式（`.x`）手动管理内存，无 GC、无协程调度，适用于高性能场景；N 模式（`.n`）自带 GC 与协程，适用于大多数应用开发。两种模式可以混合使用
- **秒级编译**：不依赖 LLVM，直接编译为机器码，同一个 UI 库 Nax 编译仅需 1.0 秒，Rust 需要 39.8 秒
- **百万级协程**：内置 `go`、`channel`、`select`、`future`，基于共享栈协程，创建 100 万个协程仅需 0.56 秒
- **零开销 C FFI**：调用 C 函数无性能损耗，支持链接静态库，1 亿次调用仅需 73 ms，Go 需要 2,178 ms
- **类型安全**：支持泛型、接口、tagged union 与模式匹配，编译期检查空值（`T?`）与错误（`T!`）
- **编译期宏**：卫生宏，支持代码模板与多模式匹配，宏体可在编译期运行
- **完整工具链**：自带汇编器、链接器、包管理、代码格式化、单元测试和 LSP，支持交叉编译到 Linux、macOS 与 Windows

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
