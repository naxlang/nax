<p align="center"><img src="nls/assets/nax-lang-icon.svg" width="120" alt="Nax logo"></p>

<h1 align="center">The Nax Programming Language</h1>

<p align="center">
  A general-purpose system programming language and compiler, designed to build high-performance, safe, and reliable cross-platform software in a <strong>concise and elegant</strong> way.
</p>

<p align="center">
  <a href="https://naxlang.org">Website</a> ·
  <a href="https://naxlang.org/docs/get-started">Get started</a> ·
  <a href="https://naxlang.org/docs/x-syntax">X Syntax</a> ·
  <a href="https://naxlang.org/docs/syntax">N Syntax</a> ·
  <a href="https://naxlang.org/playground">Playground</a> ·
  <a href="README_CN.md">简体中文</a>
</p>

<p align="center">
  <a href="https://github.com/naxlang/nax/releases"><picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/github/release/naxlang/nax.svg?variant=ghost&amp;font=geist-mono&amp;mode=dark&amp;label=RELEASE&amp;logo=lu:Tag&amp;valueColor=60A5FA"><img alt="Release" src="https://shieldcn.dev/github/release/naxlang/nax.svg?variant=ghost&amp;font=geist-mono&amp;mode=light&amp;label=RELEASE&amp;logo=lu:Tag&amp;valueColor=2563EB"></picture></a>
  <a href="https://github.com/naxlang/nax/actions/workflows/test.yml"><picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/github/ci/naxlang/nax.svg?variant=ghost&amp;font=geist-mono&amp;mode=dark&amp;label=TEST&amp;workflow=test.yml&amp;branch=master&amp;valueColor=4ADE80"><img alt="Test" src="https://shieldcn.dev/github/ci/naxlang/nax.svg?variant=ghost&amp;font=geist-mono&amp;mode=light&amp;label=TEST&amp;workflow=test.yml&amp;branch=master&amp;valueColor=16A34A"></picture></a>
  <a href="https://github.com/naxlang/nax"><picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/github/stars/naxlang/nax.svg?variant=ghost&amp;font=geist-mono&amp;mode=dark&amp;label=STARS&amp;logo=lu:Star&amp;valueColor=FB923C"><img alt="Stars" src="https://shieldcn.dev/github/stars/naxlang/nax.svg?variant=ghost&amp;font=geist-mono&amp;mode=light&amp;label=STARS&amp;logo=lu:Star&amp;valueColor=EA580C"></picture></a>
  <a href="#license"><picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/badge/LICENSE-Apache--2.0.svg?variant=ghost&amp;font=geist-mono&amp;mode=dark&amp;logo=lu:Scale"><img alt="License: Apache-2.0" src="https://shieldcn.dev/badge/LICENSE-Apache--2.0.svg?variant=ghost&amp;font=geist-mono&amp;mode=light&amp;logo=lu:Scale"></picture></a>
  <br>
  <a href="#installation"><picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/badge/macOS.svg?variant=ghost&amp;font=geist-mono&amp;mode=dark&amp;logo=apple"><img alt="macOS" src="https://shieldcn.dev/badge/macOS.svg?variant=ghost&amp;font=geist-mono&amp;mode=light&amp;logo=apple"></picture></a>
  <a href="#installation"><picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/badge/Linux.svg?variant=ghost&amp;font=geist-mono&amp;mode=dark&amp;logo=linux"><img alt="Linux" src="https://shieldcn.dev/badge/Linux.svg?variant=ghost&amp;font=geist-mono&amp;mode=light&amp;logo=linux"></picture></a>
  <a href="#installation"><picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/badge/Windows.svg?variant=ghost&amp;font=geist-mono&amp;mode=dark&amp;logo=lu:Grid2X2"><img alt="Windows" src="https://shieldcn.dev/badge/Windows.svg?variant=ghost&amp;font=geist-mono&amp;mode=light&amp;logo=lu:Grid2X2"></picture></a>
</p>

## Benchmarks

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/benchmark-dark.svg">
  <img src="docs/images/benchmark-light.svg" width="100%" alt="Benchmarks of Nax against Rust, C, Go and Node.js">
</picture>

<sub>Apple M4. Test program: <a href="https://github.com/weiwenhao/cpui-x/blob/main/benchmark/screens.x">Nax source</a>, <a href="https://github.com/weiwenhao/cpui-x/tree/main/benchmark/cpui">Rust source</a>. Data: <a href="https://github.com/weiwenhao/cpui-x/tree/main/benchmark">CPUI-X</a>, <a href="https://github.com/nature-lang/benchmark">benchmark</a></sub>

## Examples

### X mode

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

### N mode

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

## Features

- Two run modes chosen by file suffix: `.n` files run with GC and shared-stack coroutines, `.x` files run without GC or runtime and manage memory through allocators, with interop between the two
- Portable, maintainable, and extensible assembly that mixes variables and registers, with SIMD up to 512 bits and custom machine instructions per CPU architecture via `inst`
- Compiles directly to machine code without LLVM, with a built-in assembler, linkers, and bundled target sysroots for cross-compilation
- Built-in concurrency primitives `go`, `future`, `channel`, and `select`, on shared-stack coroutines and libuv network IO, switching millions of times per second
- High-performance GC and memory allocator with very short STW pauses; follows the system ABI for zero-overhead C FFI
- Hygienic compile-time macros whose bodies run as code in the compiler
- Lightweight, concise syntax and complete type system with generics, enum, tagged union, interface, nullable(`?`), and errors as values via `errdef` and `catch`
- `test` is first-class and written directly in source files, with the `npkg` package manager included

## Projects

- [Nacoo](https://github.com/weiwenhao/nacoo): native macOS launcher built on CPUI-X, 3.7 MB binary, 11.8 MB runtime memory, 1.1 s build
- [CPUI-X](https://github.com/weiwenhao/cpui-x): cross-platform native desktop UI library rendered on CPU, 20,200 FPS average across 46 screens
- [naxui](https://github.com/wzzc-dev/naxui): native GPU-rendered declarative UI framework for desktop and Web
- [Dbdriver](https://github.com/weiwenhao/dbdriver): MySQL, PostgreSQL, and Redis database driver
- [API Framework](https://github.com/weiwenhao/emoji-api): RESTful API example, also usable as an API framework
- [Llama.n](https://github.com/weiwenhao/llama.n): Llama 2 model inference implementation
- [Tetris Game](https://github.com/weiwenhao/tetris): Tetris game, macOS only
- [Playground Server](https://github.com/weiwenhao/playground): Playground server API implementation

## Installation

```sh
curl -fsSL https://raw.githubusercontent.com/naxlang/nax/master/INSTALL.sh | bash
```

Or download a package from [Releases](https://github.com/naxlang/nax/releases). See [Get started](https://naxlang.org/docs/get-started).

## Documentation

- [Get started](https://naxlang.org/docs/get-started)
- [X Syntax](https://naxlang.org/docs/x-syntax)
- [N Syntax](https://naxlang.org/docs/syntax)
- [Standard library](https://naxlang.org/stds/co)
- [Playground](https://naxlang.org/playground)
- [Syntax examples](https://github.com/naxlang/nax/tree/master/tests/features/cases)
- [Building from source](DEVELOPMENT.md)

## License

[Apache License 2.0](LICENSE-APACHE) for the compiler and the runtime, [MIT License](LICENSE-MIT) for the standard library and other Nax source files.

Nax was formerly known as Nature.
