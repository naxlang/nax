<p align="center"><img src="nls/assets/nax-lang-icon.svg" width="120" alt="Nax logo"></p>

<h1 align="center">Nax 编程语言</h1>

<p align="center">通用系统型编程语言，内置可移植汇编</p>

<p align="center">
  <a href="https://github.com/naxlang/nax/releases"><img src="https://img.shields.io/github/v/release/naxlang/nax?label=release" alt="Release"></a>
  <a href="https://github.com/naxlang/nax/actions/workflows/test.yml"><img src="https://github.com/naxlang/nax/actions/workflows/test.yml/badge.svg?branch=master" alt="Test"></a>
</p>

<p align="center">
  <a href="https://naxlang.org/cn">官网</a> ·
  <a href="https://naxlang.org/cn/docs/get-started">快速开始</a> ·
  <a href="https://naxlang.org/cn/docs/syntax">文档</a> ·
  <a href="https://naxlang.org/cn/playground">Playground</a> ·
  <a href="README.md">English</a>
</p>

## 特性

- 在 `.x` 文件中直接写汇编，自动分配寄存器，支持最高 512 位 SIMD，同一份源码可构建 arm64 与 amd64
- 两种运行模式：X 模式（`.x`）无 GC、无运行时开销，N 模式（`.n`）使用 GC 与共享栈协程，两者可以互相 import
- 内置并发原语 go、future、channel、select，每秒能够进行数百万次协程切换
- 完善的类型系统，支持 generics、enum、tagged union、interface、nullable(?)、errable(!)
- 直接编译为机器码，不依赖 LLVM，自带汇编器和链接器，支持交叉编译
- 零开销 C FFI，可以链接任意语言构建的静态库
- 编译期卫生宏
- 自带包管理 npkg、格式化 nax fmt 和编辑器 LSP，测试直接写在源码文件中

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

也可以到 [Releases](https://github.com/naxlang/nax/releases) 下载安装包，安装步骤见[快速开始](https://naxlang.org/cn/docs/get-started)。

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
