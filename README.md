# The Nax Programming Language

A progressive general-purpose programming language, from GC to portable assembly, from application development to systems programming, for building high-performance, cross-platform software in a concise and elegant way.

<p>
<a href="https://github.com/naxlang/nax/releases"><picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/github/release/naxlang/nax.svg?variant=ghost&amp;font=geist-mono&amp;padX=0&amp;mode=dark&amp;label=RELEASE&amp;logo=lu:Tag&amp;valueColor=60A5FA"><img alt="Release" src="https://shieldcn.dev/github/release/naxlang/nax.svg?variant=ghost&amp;font=geist-mono&amp;padX=0&amp;mode=light&amp;label=RELEASE&amp;logo=lu:Tag&amp;valueColor=2563EB"></picture></a>&nbsp;&nbsp;&nbsp;
<a href="https://github.com/naxlang/nax/actions/workflows/test.yml"><picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/github/ci/naxlang/nax.svg?variant=ghost&amp;font=geist-mono&amp;padX=0&amp;mode=dark&amp;label=CI&amp;workflow=test.yml&amp;branch=master&amp;valueColor=4ADE80"><img alt="CI" src="https://shieldcn.dev/github/ci/naxlang/nax.svg?variant=ghost&amp;font=geist-mono&amp;padX=0&amp;mode=light&amp;label=CI&amp;workflow=test.yml&amp;branch=master&amp;valueColor=16A34A"></picture></a>&nbsp;&nbsp;&nbsp;
<a href="https://github.com/naxlang/nax"><picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/github/stars/naxlang/nax.svg?variant=ghost&amp;font=geist-mono&amp;padX=0&amp;mode=dark&amp;label=STARS&amp;logo=lu:Star&amp;valueColor=FB923C"><img alt="Stars" src="https://shieldcn.dev/github/stars/naxlang/nax.svg?variant=ghost&amp;font=geist-mono&amp;padX=0&amp;mode=light&amp;label=STARS&amp;logo=lu:Star&amp;valueColor=EA580C"></picture></a>&nbsp;&nbsp;&nbsp;
<a href="#installation"><picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/badge/macOS.svg?variant=ghost&amp;font=geist-mono&amp;padX=0&amp;mode=dark&amp;logo=apple"><img alt="macOS" src="https://shieldcn.dev/badge/macOS.svg?variant=ghost&amp;font=geist-mono&amp;padX=0&amp;mode=light&amp;logo=apple"></picture></a>&nbsp;&nbsp;&nbsp;
<a href="#installation"><picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/badge/Linux.svg?variant=ghost&amp;font=geist-mono&amp;padX=0&amp;mode=dark&amp;logo=linux"><img alt="Linux" src="https://shieldcn.dev/badge/Linux.svg?variant=ghost&amp;font=geist-mono&amp;padX=0&amp;mode=light&amp;logo=linux"></picture></a>&nbsp;&nbsp;&nbsp;
<a href="#installation"><picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/badge/Windows.svg?variant=ghost&amp;font=geist-mono&amp;padX=0&amp;mode=dark&amp;logo=lu:Grid2X2"><img alt="Windows" src="https://shieldcn.dev/badge/Windows.svg?variant=ghost&amp;font=geist-mono&amp;padX=0&amp;mode=light&amp;logo=lu:Grid2X2"></picture></a>&nbsp;&nbsp;&nbsp;
<a href="https://x.com/nax_lang"><picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/badge/%40nax__lang.svg?variant=ghost&amp;font=geist-mono&amp;padX=0&amp;mode=dark&amp;logo=x"><img alt="X: @nax_lang" src="https://shieldcn.dev/badge/%40nax__lang.svg?variant=ghost&amp;font=geist-mono&amp;padX=0&amp;mode=light&amp;logo=x"></picture></a>&nbsp;&nbsp;&nbsp;
<a href="README_CN.md"><picture><source media="(prefers-color-scheme: dark)" srcset="docs/images/badge-zh-dark.svg"><img alt="中文" src="docs/images/badge-zh-light.svg"></picture></a>
</p>

## Benchmarks

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/benchmark-dark.svg">
  <img src="docs/images/benchmark-light.svg" width="100%" alt="Benchmarks of Nax against Rust, C, Go and Node.js">
</picture>

<sub>Apple M4. Data: <a href="https://github.com/weiwenhao/cpui-x/tree/main/benchmark">CPUI-X</a>, <a href="https://github.com/nature-lang/benchmark">benchmark</a></sub>

## Examples

### X mode

```js
import allocator.arena

type track_t = struct {
    [f32;1024] samples
    i64 len
}

asm amplify(ptr<track_t> t, i64 n) {
    i64 R0 = 0 // R0 maps directly to a physical register
loop:
    f32x16 v = VLD [t + R0 * 4]
    v = VADD v, v // v is a variable assigned a register by the compiler
    [t + R0 * 4] = VST v
    R0 = ADD R0, 16
    BLT R0, n, loop
    RET
}

fn main() {
    var ar = arena.init(8192)
    defer ar.deinit()

    var voice = ar.new(track_t{samples: [0.5; 1024], len: 1024})
    amplify(voice, voice.len)
    println(voice.samples[0]) // 1.000000
}
```

### N mode

```js
import http
import http.client
import co

fn serve():void! {
    var app = http.server()
    app.get('/hello', fn(http.request_t req, ref<http.response_t> res):void! {
        res.send('hello nax')
    })
    app.listen(8888)
}

fn main() {
    go serve()
    co.sleep(100)
    var resp = client.new().get('http://127.0.0.1:8888/hello').send()
    println(resp.status, resp.text())
}
```

## Features

- Fully self-developed compiler, no LLVM dependency, extremely fast compilation, and cross-platform cross-compilation
- Portable, maintainable, and extensible assembly that mixes variables and registers, with SIMD up to 512 bits and custom instruction sets per CPU architecture
- Hybrid run modes: N mode with GC and coroutines, X mode with no GC and manual memory management, and native communication between N and X
- N mode has a built-in high-performance GC and memory allocator with very short STW pauses
- N mode has built-in high-performance shared-stack coroutines (million QPS) and concurrency primitives `go`, `future`, `channel`, and `select`
- Complete type system with generics, enum, tagged union, interface, nullable(`?`), and errable(`!`)
- `test` is a first-class citizen, written directly in source files, with the `npkg` package manager built in
- Hygienic macros / zero-overhead C calls / high-performance IO based on libuv / built-in common data structures and standard library / static linking for simple deployment, and more

## Projects

- [Nacoo](https://github.com/weiwenhao/nacoo): native macOS launcher built on CPUI-X, 3.7 MB binary, 11.8 MB runtime memory, 1.1 s build
- [CPUI-X](https://github.com/weiwenhao/cpui-x): cross-platform native desktop UI library rendered on CPU, 20,200 FPS average across 46 screens
- [NaxUI](https://github.com/wzzc-dev/naxui): native GPU-rendered declarative UI framework for desktop and Web
- [Dbdriver](https://github.com/weiwenhao/dbdriver): MySQL, PostgreSQL, and Redis database driver
- [API Framework](https://github.com/weiwenhao/emoji-api): RESTful API example, also usable as an API framework
- [Llama.n](https://github.com/weiwenhao/llama.n): Llama 2 model inference implementation
- [Tetris Game](https://github.com/weiwenhao/tetris): Tetris game, macOS only
- [Playground Server](https://github.com/weiwenhao/playground): Playground server API implementation

## Installation

```sh
curl -fsSL https://naxlang.org/install | bash
```

After installing, restart your terminal. Run `nax -v` to check the version and `nax -h` for help:

```sh
> nax -v
nax v0.8.0 - release build 2026-12-30
```

Packages can be downloaded from [Releases](https://github.com/naxlang/nax/releases). See [Get started](https://naxlang.org/docs/get-started) for the installation steps.

## Documentation

- [Get started](https://naxlang.org/docs/get-started)
- [X Syntax](https://naxlang.org/docs/x-syntax)
- [N Syntax](https://naxlang.org/docs/syntax)
- [Standard library](https://naxlang.org/stds/co)
- [Playground](https://naxlang.org/playground)
- [Syntax examples](https://github.com/naxlang/nax/tree/master/tests/features/cases)
- [Building from source](DEVELOPMENT.md)

## Recommended communities

<table>
<tr>
<td width="200" align="center"><a href="https://linux.do/"><img src="docs/images/friend-linuxdo.png" height="56" alt="LINUX DO"></a></td>
<td><b><a href="https://linux.do/">LINUX DO</a></b>: "Where possible begins." Its culture is sincerity, friendliness, unity and professionalism.</td>
</tr>
<tr>
<td width="200" align="center"><a href="https://www.v2ex.com/"><img src="docs/images/friend-v2ex.png" height="56" alt="V2EX"></a></td>
<td><b><a href="https://www.v2ex.com/">V2EX</a></b>: a community of creative workers, talking about programming, design, hardware, games and more.</td>
</tr>
</table>

## License

[Apache License 2.0](LICENSE-APACHE) for the compiler and the runtime, [MIT License](LICENSE-MIT) for the standard library and other Nax source files.
