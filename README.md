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

- **Portable assembly**: one assembly source builds for arm64 and amd64, with typed variables, automatic register allocation, vectors up to 512 bits and custom machine instructions through `inst`
- **Two modes**: X mode (`.x`) has no GC and no scheduler, for performance-critical code. N mode (`.n`) has a GC and coroutines, for applications. One project can mix both
- **Compiles in a second**: source goes straight to machine code, without LLVM. The same UI library takes 1.0 s to compile in Nax and 39.8 s in Rust
- **Millions of coroutines**: shared-stack coroutines with `go`, `channel`, `select` and `future`. Creating 1 million takes 0.56 s
- **Zero-overhead C FFI**: calls C functions directly and links static libraries. 100 million calls take 73 ms, against 2,178 ms in Go
- **Type safety**: null (`T?`) and errors (`T!`) are part of the type system and checked at compile time, along with generics, interfaces, tagged unions and pattern matching
- **Compile-time metaprogramming**: hygienic macros are written in Nax, run in the compiler and generate code
- **Complete toolchain**: assembler, linkers, package manager, formatter, test runner and language server included, with cross-compilation to Linux, macOS and Windows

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
