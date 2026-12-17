<p align="center"><img src="nls/assets/nax-lang-icon.svg" width="120" alt="Nax logo"></p>

# Nax Programming Language  
  
A general-purpose system programming language and compiler, designed to build high-performance, safe and reliable, and cross-platform software in a concise and elegant way.

## Features

- Lightweight, concise, and consistent syntax design, easy to master and get started quickly
- Strong type system, static analysis and compilation, memory safety, and errors as values with errdef and catch, making it easy to write secure and reliable software
- Built-in concurrency primitives: go/future/channel/select
- Comprehensive type system supporting generics, enum, tagged union, interface, nullable(?), errable(!)
- Compiles directly to machine code for the target platform, does not rely on LLVM, and supports cross-compilation.
- Simple deployment and efficient compilation with bundled target sysroots and statically linked third-party runtimes
- High-performance C FFI implementation with zero-overhead calls to C standard library functions
- High-performance GC implementation with very short STW (Stop The World)
- Two run modes chosen by file suffix: `.n` files run with a GC, `.x` files run without GC or runtime and manage memory through allocators
- High-performance memory allocator implementation, referencing tcmalloc
- High-performance shared-stack coroutine implementation, capable of millions of coroutine switches per second
- High-performance IO based on libuv implementation
- High-performance runtime and compiler based on pure C implementation
- Built-in data structures vec/string/map/set/tup and common standard library implementations
- Test as a first-class citizen, write test directly in source files
- Centralized package management system npkg
- Editor LSP support
  
## Overview

> nax was formerly known as nature and has been renamed to nax.

The nax programming language has reached an early usable version, and its core syntax features are now in place. The GC-free run mode for `.x` files is available as a first version. Key features still to be completed include LLM coding adaptation, the C target and the WASM 3.0 target.

The current version supports compilation for the following targets: linux_amd64, linux_arm64, linux_riscv64, darwin_amd64, darwin_arm64, and windows_amd64.

Nax includes a set of test cases and standard libraries to test the usability of basic functionality and syntax, includes a set of small to medium-sized projects to test overall usability, but has not yet been tested in large-scale projects.
  
Official website: https://naxlang.org  



## Install  
  
Download and extract the nax installer from [releases](https://github.com/naxlang/nax/releases) (note the correct permissions). Move the extracted nax folder to `/usr/local/` and add the `/usr/local/nax/bin` directory to the system environment variable.  
  
> If you need to install into another directory you need to manually set the NAX_ROOT environment variable to the corresponding directory  
  
Run the `nax -v` command to check the version, and run the `nax -h` command to check the help  
  
```sh
> nax -v
nax vx.x.x - release build 1970-01-01
```   

create a main.n file  
  
```js
import fmt   
    
fn main() {   
    fmt.printf('hello nax')
}   
```   

compile and execute  
  
```sh
> nax build main.n && ./main   
hello nax 
```   

Cross-compile a Windows x64 console executable from a supported host:

```sh
nax build --target windows_amd64 main.n
```

This produces `main.exe` using Nax's built-in COFF/PE linker and bundled
Windows sysroot. Clang, LLD, MSVC, the Windows SDK, MinGW, and Zig are not
required on the final-user build path.

## Run modes

Nax has two run modes, chosen by the file suffix. `.n` files run with a GC, and the whole runtime is scheduled through coroutines, which suits most applications. `.x` files run without a GC or coroutines, and memory is managed by hand, which suits performance-critical applications.

`.n` and `.x` can import each other. `.n` calls `.x` functions directly, while `.x` can only call `.n` through `go`, which starts a coroutine. The future that `go` returns carries the result back to the `.x` code.

```js
// util.n
pub fn sum(int n):int {
    int total = 0
    for int i = 1; i <= n; i += 1 {
        total += i
    }
    return total
}
```

```js
// main.x
import 'util.n'

fn main() {
    var fu = go util.sum(100)
    var total = fu.await() catch e {
        -1
    }
    fu.deinit() // a future in .x is freed by hand
    println(total) // 5050
}
```

### Closures

In `.n` and `.x`, each capturing closure has its own concrete struct type. The captured fields follow the struct layout and ABI. Passing or returning a closure copies its value. `.n` shares mutable captures through GC-managed cells and stores read-only captures inline. `.x` copies all captures. A function parameter declared as `fn():int` specializes to the concrete closure type at each call, so separate callback parameters can have different captures. Use `ptr<fn():int>` and `(*callback)()` when a function must mutate the caller's closure in place.

```js
// main.x
fn counter(int n):fn():int {
    return fn():int {
        n += 1
        return n
    }
}

fn apply(fn():int f):int {
    return f()
}

fn main() {
    var f = counter(10)
    var g = f
    println(f(), apply(f), g()) // 11 11 11
}
```

Closure types must match when assigning or returning values. To hold different closure types in one runtime-selected value, declare an interface with a call method and store the closures in types that implement it.

## Documentation  
  
Quick start https://naxlang.org/docs/get-started

Syntax documentation https://naxlang.org/docs/syntax

Standard library documentation https://naxlang.org/stds/co

Try in browser https://naxlang.org/playground  
  
## Examples

MySQL/PostgreSQL/Redis drivers https://github.com/weiwenhao/dbdriver

SQLite driver https://github.com/weiwenhao/nature-sqlite

API Framework https://github.com/weiwenhao/emoji-api

Lightweight container packaging tool and runtime https://github.com/weiwenhao/parker

Llama2 inference model implementation https://github.com/weiwenhao/llama.n

Tetris implementation based on raylib https://github.com/weiwenhao/tetris

Nax WebView Package https://github.com/wzzc-dev/nature-webview

More syntax examples https://github.com/naxlang/nax/tree/master/tests/features/cases


## Design Philosophy

The Nax programming language is a lightweight, simple, and easy-to-learn programming language that references golang in terms of design philosophy and runtime architecture.

Nax focuses on memory safety in its syntax design, has comprehensive type system support and convenient error handling methods, uses files, or directories declared with `mod`, as module units, and adopts a centralized package management approach based on package.toml.

Nax natively supports concurrency primitive go+select+channel, which has excellent concurrency performance in highly concurrent IO applications. Performance will be further improved when the official version is released.

Nax has a self-developed compiler, assembler, and built-in ELF, Mach-O, and
COFF/PE linkers, making Nax more flexible and controllable without requiring
LLVM or a host linker on the ordinary build path. The source code is simple
without complex third-party dependencies, making it easy to participate in
contributions and perform highly customized optimizations according to language
and technology development.

Benefiting from simple syntax design, automated memory management, compile-time static analysis and other features, it brings extremely low coding burden, making the Nax programming language very suitable for AI coding and programming beginners.

As a general-purpose programming language, based on existing language features and standard library implementations, Nax can be used in various fields such as web development, command-line programs, databases, network middleware, container systems, IoT devices, programming education, operating systems, game engines and game development.

## Benchmark

https://github.com/nature-lang/benchmark

Linux Ubuntu VM（Kernel version 6.17.8，aarch64, Mac M4, 9 cores, 8G memory）

**IO: HTTP Server**

`ab -n 100000 -c 1000 http://127.0.0.1:8888/`

| Language | Version | QPS (req/sec) | Mean Response Time |
|----------|---------|---------------|---------------------|
| Nax | v0.7.2  | ~104,000 | 9 ms |
| Go | 1.25.5  | ~90,000 | 11 ms |
| Node.js | v25.2.0 | ~66,000 | 14 ms |

**Call: Fibonacci(45) time consumed**

| Language | Version | Mean Time |
|----------|---------|-----------|
| Nax | weekly.2026.50 | ~482 ms |
| Rust | 1.100.1 | ~539 ms |
| C | clang 19.1.7 | ~552 ms |
| Go | 1.26.1 | ~825 ms |

**CPU: Calculate 1 billion times π**

| Language | Version | Mean Time |
|----------|---------|-----------|
| Nax SIMD | weekly.2026.50 | ~139 ms |
| C SIMD | gcc 13.3.0 | ~204 ms |
| Rust SIMD | 1.100.1 | ~216 ms |
| Go | 1.27.4 | ~295 ms |

**FFI: Calling 100 million c fn sqrt time consumed**

| Language | Version | Mean Time |
|----------|---------|-----------|
| Nax | v0.7.2  | ~73 ms |
| Go | 1.25.5  | ~2178 ms |

**Coroutine: 1 Million Coroutine Time/Memory consumed**

| Language | Version | Creation Time | Dispatch Time | Peak Memory |
|----------|---------|---------------|---------------|-------------|
| Nax | v0.7.2  | ~559 ms | ~589 ms       | ~969 MB |
| Go | 1.25.5  | ~1035 ms | ~1047 ms      | ~2580 MB |
  
## Contribution Guidelines

Development Guide https://github.com/naxlang/nax/blob/master/DEVELOPMENT.md

Contribution Guide https://naxlang.org/docs/contribute

TODO  https://github.com/naxlang/nax/issues/131
  
## License  
  
The source code for the compiler frontend, backend, and runtime of this project is restricted by the Apache License (Version 2.0). Nax source files (.n and .x) such as standard libraries included in the current project use the MIT license.
