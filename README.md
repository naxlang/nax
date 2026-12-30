<p align="center"><img src="nls/assets/nax-lang-icon.svg" width="120" alt="Nax logo"></p>

<h1 align="center">Nax</h1>

<p align="center">
  <b>A systems language with portable assembly.</b><br>
  Write SIMD once and run it on NEON, SSE, AVX2 and AVX-512.<br>
  Write the rest in the same language, with a GC and coroutines, or with no runtime at all.
</p>

<p align="center">
  <a href="https://github.com/naxlang/nax/releases"><img src="https://img.shields.io/github/v/release/naxlang/nax?label=release" alt="Latest release"></a>
  <a href="https://github.com/naxlang/nax/actions/workflows/test.yml"><img src="https://github.com/naxlang/nax/actions/workflows/test.yml/badge.svg?branch=master" alt="Tests"></a>
  <a href="https://github.com/naxlang/nax"><img src="https://img.shields.io/github/stars/naxlang/nax?style=flat" alt="GitHub stars"></a>
</p>

<p align="center">
  <a href="https://naxlang.org">Website</a> ·
  <a href="https://naxlang.org/playground"><b>Try it in the browser</b></a> ·
  <a href="https://naxlang.org/docs/get-started">Get started</a> ·
  <a href="https://naxlang.org/docs/syntax">Syntax</a> ·
  <a href="README_CN.md">简体中文</a>
</p>

## Same 46 screens. 4.7× the frames.

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/images/frames-dark.svg">
    <img src="docs/images/frames-light.svg" width="720" alt="Time to draw 10,000 frames: 0.50 seconds in Nax, 2.30 seconds in Rust">
  </picture>
</p>

[CPUI](https://github.com/DEEIX-AI/cpui) is a UI library written in Rust. [CPUI-X](https://github.com/weiwenhao/cpui-x) brings it to Nax, and we wrote the same 46 screens in both, line by line: tables, editors, charts, dialogs.

| | CPUI (Rust) | CPUI-X (Nax) | |
|---|---:|---:|---:|
| Frame rate, Apple M4 | 4,340 FPS | **20,200 FPS** | **4.7×** |
| Frame rate, Core i5-10500 | 1,700 FPS | **7,910 FPS** | **4.7×** |
| Startup | 8.7 ms | **4.0 ms** | 2.2× |
| CPU usage at 60 FPS | 10.2% | **5.1%** | 2.0× |
| Full build | 39.8 s | **1.0 s** | 40× |

<sub>Apple M4 unless noted. <a href="https://github.com/weiwenhao/cpui-x/tree/main/benchmark">Method and full results</a></sub>

Less than 7% of the code in CPUI-X is assembly, in the loops that need it. The rest is ordinary Nax. It is one language, and one command builds it all.

[Nacoo](https://github.com/weiwenhao/nacoo) is a complete macOS launcher built on CPUI-X. It is 3.7 MB on disk, takes 11.8 MB of memory while open, and `nax build` finishes in 1.1 seconds:

<p align="center"><a href="https://github.com/weiwenhao/nacoo"><img src="https://raw.githubusercontent.com/weiwenhao/nacoo/main/docs/images/launcher.jpg" width="720" alt="Nacoo, a macOS launcher written in Nax"></a></p>

## Install

macOS and Linux:

```sh
curl -fsSL https://raw.githubusercontent.com/naxlang/nax/master/INSTALL.sh | bash
```

Or download a package from [releases](https://github.com/naxlang/nax/releases), move the `nax` folder to `/usr/local/`, and add `/usr/local/nax/bin` to your `PATH`.

```js
// hello.n
fn main() {
    println('hello nax')
}
```

```sh
nax build -o hello hello.n && ./hello
```

## Assembly you write once

```js
// simd.x
pub asm mul(ptr<f32> a, ptr<f32> b, i64 n) {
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

Variables have types, and the compiler picks the registers and follows the calling convention. That one `VMUL` becomes what each CPU does best:

| arm64 NEON | amd64 SSE | amd64 AVX2 | amd64 AVX-512 |
|:---:|:---:|:---:|:---:|
| 4 × `fmul.4s` | 4 × `mulps xmm` | 2 × `vmulps ymm` | 1 × `vmulps zmm` |

Calling it takes an import. No build script, no intrinsics headers, no second toolchain:

```js
// main.n
import 'simd.x'

fn main() {
    [f32;16] a = [1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16]
    [f32;16] b = [2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2]

    simd.mul(&a[0], &b[0], 16)
    println(a[0], a[15]) // 2.000000 32.000000
}
```

Need an instruction Nax does not have yet? Define it yourself with `inst` and use it like a built-in one.

## One language, two modes

The file suffix decides how a file runs, and the two kinds import each other.

| | `.n` | `.x` |
|---|---|---|
| Memory | Garbage collected | Yours, through allocators |
| Runtime | Coroutines, channels, async IO | None |
| Hello world, macOS arm64 | 166 KB | 59 KB |
| Made for | Servers, tools, applications | Engines, UI, hot loops |

Start in `.n`. When one loop needs everything the CPU has, move that loop to `.x` and leave the rest alone.

A JSON API in `.n`, with nothing but the standard library:

```js
// api.n
import http
import json

errdef NOT_FOUND 'user not found'

type user_t = struct{
    int id
    string name
}

fn find_user(string query):user_t! {
    if query != 'id=1' {
        throw NOT_FOUND
    }
    return user_t{id: 1, name: 'Ada'}
}

fn main() {
    var app = http.server()

    app.get('/user', fn(http.request_t req, ref<http.response_t> res):void! {
        var user = find_user(req.query) catch err {
            res.status = 404
            res.send(err.msg())
            return
        }
        res.send(json.serialize(user))
    })

    app.listen(8888)
}
```

## What you get

- **A compiler that stands alone.** Nax has its own code generator, assembler, and ELF, Mach-O and COFF/PE linkers. No LLVM.
- **Cross-compilation with one flag.** `nax build --target linux_arm64 main.n`. Targets: Linux on amd64, arm64 and riscv64, macOS on amd64 and arm64, Windows on amd64.
- **C at no extra cost.** Functions follow the system ABI, so a call into C is a plain call. Link static libraries from any language.
- **Errors you cannot forget.** `T!` marks a function that can fail, and the compiler makes the caller `catch` the error or pass it on.
- **A modern type system.** Generics, enums, tagged unions, interfaces, nullable types and pattern matching.
- **Hygienic macros** that run as ordinary code in the compiler.
- **Tools in the box.** Tests next to the code with `nax test`, formatting with `nax fmt`, the `npkg` package manager and the `nls` language server.

## Benchmarks

Portable asm. Every language runs the same algorithm, C with NEON intrinsics and Rust with `std::simd` for π:

| | Nax asm | Rust | C | Go |
|---|---:|---:|---:|---:|
| Fibonacci(45) | **482 ms** | 539 ms | 552 ms | 825 ms |
| π, 1 billion rounds | **139 ms** | 216 ms | 204 ms | 295 ms |

`.n`, with the GC and coroutines:

| | Nax | Go |
|---|---:|---:|
| HTTP server | **104,000 req/s** | 90,000 req/s |
| Start 1 million coroutines | **559 ms** | 1,035 ms |
| Peak memory of 1 million coroutines | **969 MB** | 2,580 MB |
| 100 million calls into C | **73 ms** | 2,178 ms |

<sub>Linux arm64 on an Apple M4. <a href="https://github.com/nature-lang/benchmark">Source code, versions and method</a></sub>

## Built with Nax

- [CPUI-X](https://github.com/weiwenhao/cpui-x): native desktop UI drawn on the CPU, for macOS, Linux and Windows
- [Nacoo](https://github.com/weiwenhao/nacoo): a macOS launcher with clipboard history, file search and emoji
- [NaxUI](https://github.com/wzzc-dev/naxui): a declarative, GPU-rendered UI framework
- [parker](https://github.com/weiwenhao/parker): packs a folder into a lightweight container you run as one executable
- [llama.n](https://github.com/weiwenhao/llama.n): Llama 2 inference in one file
- [dbdriver](https://github.com/weiwenhao/dbdriver): MySQL, PostgreSQL and Redis drivers
- [emoji-api](https://github.com/weiwenhao/emoji-api): a RESTful API you can start your own from
- [tetris](https://github.com/weiwenhao/tetris): the game, on raylib

Built something? Open a pull request and add it here.

## Join in

The compiler and runtime are plain C with few dependencies, so you can read them, build them in minutes and change them. Start with the [development guide](DEVELOPMENT.md) and the [contribution guide](https://naxlang.org/docs/contribute). A C target and a WASM 3.0 target are next on the list.

**If you want assembly to be this pleasant everywhere, give Nax a ⭐.** It helps other people find the project.

## License

The compiler and the runtime are under the [Apache License 2.0](LICENSE-APACHE). Nax source files (`.n` and `.x`), such as the standard library, are under the [MIT License](LICENSE-MIT).

<sub>Nax was called Nature until October 2026.</sub>
