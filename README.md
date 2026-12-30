<p align="center"><img src="nls/assets/nax-lang-icon.svg" width="120" alt="Nax logo"></p>

<h1 align="center">The Nax Programming Language</h1>

<p align="center">A systems programming language with portable assembly.</p>

<p align="center">
  <a href="https://github.com/naxlang/nax/releases"><img src="https://img.shields.io/github/v/release/naxlang/nax?label=release" alt="Release"></a>
  <a href="https://github.com/naxlang/nax/actions/workflows/test.yml"><img src="https://github.com/naxlang/nax/actions/workflows/test.yml/badge.svg?branch=master" alt="Test"></a>
</p>

<p align="center">
  <a href="https://naxlang.org">Website</a> ·
  <a href="https://naxlang.org/docs/get-started">Get started</a> ·
  <a href="https://naxlang.org/docs/syntax">Documentation</a> ·
  <a href="https://naxlang.org/playground">Playground</a> ·
  <a href="README_CN.md">简体中文</a>
</p>

## Features

- **Portable assembly**: typed variables, automatic register allocation and SIMD up to 512 bits, from one source for arm64 and amd64
- **Two modes**: X mode (`.x`) has no runtime and manages memory by hand, N mode (`.n`) has a GC and coroutines
- **Concurrency**: `go`, future, channel and `select`
- **Type system**: generics, enums, tagged unions, interfaces, nullable types and pattern matching
- **Error handling**: `T!` and `catch`, checked at compile time
- **C interop**: C functions are called with zero overhead
- **Macros**: hygienic, expanded at compile time
- **Native toolchain**: its own assembler and linkers, no LLVM, cross-compiles to Linux, macOS and Windows
- **Tooling**: testing, formatting, package manager and language server

## Benchmarks

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/benchmark-dark.svg">
  <img src="docs/images/benchmark-light.svg" width="100%" alt="Benchmarks of Nax against Rust, C, Go and Node.js">
</picture>

<sub>Apple M4. Sources: <a href="https://github.com/nature-lang/benchmark">language benchmarks</a>, <a href="https://github.com/weiwenhao/nacoo/tree/main/benchmark">desktop app</a>, <a href="https://github.com/weiwenhao/cpui-x/tree/main/benchmark">UI library</a></sub>

## Examples

### X mode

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

### N mode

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

## Installation

```sh
curl -fsSL https://raw.githubusercontent.com/naxlang/nax/master/INSTALL.sh | bash
```

Or download a package from [Releases](https://github.com/naxlang/nax/releases). See [Get started](https://naxlang.org/docs/get-started).

## Documentation

- [Get started](https://naxlang.org/docs/get-started)
- [Syntax](https://naxlang.org/docs/syntax)
- [Standard library](https://naxlang.org/stds/co)
- [Playground](https://naxlang.org/playground)
- [Syntax examples](https://github.com/naxlang/nax/tree/master/tests/features/cases)
- [Building from source](DEVELOPMENT.md)

## License

[Apache License 2.0](LICENSE-APACHE) for the compiler and the runtime, [MIT License](LICENSE-MIT) for the standard library and other Nax source files.

Nax was formerly known as Nature.
