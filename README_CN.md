<p align="center"><img src="nls/assets/nax-lang-icon.svg" width="120" alt="Nax logo"></p>

<h1 align="center">Nax 编程语言</h1>

<p align="center">支持可移植汇编的系统级编程语言</p>

<p align="center">
  <a href="https://github.com/naxlang/nax/releases"><img src="https://img.shields.io/github/v/release/naxlang/nax?label=release" alt="Release"></a>
  <a href="https://github.com/naxlang/nax/actions/workflows/test.yml"><img src="https://github.com/naxlang/nax/actions/workflows/test.yml/badge.svg?branch=master" alt="Test"></a>
</p>

<p align="center">
  <a href="https://naxlang.org/cn">官网</a> ·
  <a href="https://naxlang.org/cn/docs/get-started">快速开始</a> ·
  <a href="https://naxlang.org/cn/docs/syntax">文档</a> ·
  <a href="https://naxlang.org/cn/playground">在线运行</a> ·
  <a href="README.md">English</a>
</p>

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

## 基准测试

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/benchmark-cn-dark.svg">
  <img src="docs/images/benchmark-cn-light.svg" width="100%" alt="Nax 与 Rust、C、Go、Node.js 的性能对比">
</picture>

<sub>测试环境：Apple M4。数据来源：<a href="https://github.com/nature-lang/benchmark">语言基准</a>、<a href="https://github.com/weiwenhao/nacoo/tree/main/benchmark">桌面应用</a>、<a href="https://github.com/weiwenhao/cpui-x/tree/main/benchmark">UI 库</a></sub>

## 特性

- **可移植汇编**：带类型的变量、自动寄存器分配、最宽 512 位的 SIMD，一份源码支持 arm64 和 amd64
- **两种模式**：`.n` 自带 GC 和协程，`.x` 没有运行时、手动管理内存
- **并发**：`go`、future、channel 和 `select`
- **类型系统**：泛型、枚举、tagged union、接口、可空类型和模式匹配
- **错误处理**：`T!` 和 `catch`，由编译器检查
- **C 互操作**：零开销调用 C 函数
- **宏**：编译期展开的卫生宏
- **原生工具链**：自带汇编器和链接器，不依赖 LLVM，可交叉编译到 Linux、macOS 和 Windows
- **开发工具**：测试、格式化、包管理器和语言服务器

## 安装

```sh
curl -fsSL https://raw.githubusercontent.com/naxlang/nax/master/INSTALL.sh | bash
```

也可以从 [Releases](https://github.com/naxlang/nax/releases) 下载，详见[快速开始](https://naxlang.org/cn/docs/get-started)。

## 参与贡献

见[开发指南](DEVELOPMENT.md)和[贡献指南](https://naxlang.org/cn/docs/contribute)。

## 许可证

编译器和运行时使用 [Apache License 2.0](LICENSE-APACHE)，标准库等 Nax 源码使用 [MIT License](LICENSE-MIT)。

Nax 原名 Nature。
