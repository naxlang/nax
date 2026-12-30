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

Nax is a statically typed, general-purpose language that compiles to native code. Programs can use a garbage collector and coroutines, or run without any runtime and manage memory themselves. Assembly is part of the language: the same source compiles for different architectures.

```js
// scale.x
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
    [f32;16] a = [1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16]
    [f32;16] b = [2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2]

    mul(&a[0], &b[0], 16)
    println(a[0], a[15]) // 2.000000 32.000000
}
```

The compiler allocates the registers and handles the calling convention. The `VMUL` above compiles to:

| arm64 NEON | amd64 SSE | amd64 AVX2 | amd64 AVX-512 |
|:---:|:---:|:---:|:---:|
| 4 × `fmul.4s` | 4 × `mulps xmm` | 2 × `vmulps ymm` | 1 × `vmulps zmm` |

## Features

- **Portable assembly.** `asm` functions use typed variables and a common instruction set for arm64, amd64 and riscv64, with SIMD vectors of 128 to 512 bits on arm64 and amd64. `inst` adds custom machine instructions.
- **Two run modes.** `.n` files run with a garbage collector and coroutines. `.x` files run without a GC or runtime and use explicit allocators. They can import each other.
- **Concurrency.** `go`, futures, channels and `select`, on shared-stack coroutines and asynchronous IO.
- **Type system.** Generics, enums, tagged unions, interfaces, nullable types (`T?`) and pattern matching.
- **Error handling.** Errors are values. A function that can fail returns `T!`, and the caller has to `catch` the error or pass it on.
- **C interoperability.** Functions follow the system ABI, so calling C has no overhead. Static libraries can be linked directly.
- **Macros.** Hygienic macros that run at compile time.
- **Native toolchain.** Built-in assembler and ELF, Mach-O and COFF/PE linkers, with cross-compilation. Nax does not depend on LLVM.
- **Tooling.** Test runner, formatter, package manager (`npkg`) and language server (`nls`).

## Installation

On macOS and Linux:

```sh
curl -fsSL https://raw.githubusercontent.com/naxlang/nax/master/INSTALL.sh | bash
```

You can also download a package from [Releases](https://github.com/naxlang/nax/releases), move the `nax` directory to `/usr/local/`, and add `/usr/local/nax/bin` to your `PATH`.

## Usage

Create `main.n`:

```js
fn main() {
    println('hello nax')
}
```

```sh
nax build main.n && ./main                # build and run
nax build --target linux_arm64 main.n     # cross-compile
nax test main.n                           # run the tests in a file
```

Supported targets: `linux_amd64`, `linux_arm64`, `linux_riscv64`, `darwin_amd64`, `darwin_arm64`, `windows_amd64`.

## Examples

### Concurrency

```js
// sum.n
fn sum(int from, int to):int {
    int total = 0
    for int i = from; i < to; i += 1 {
        total += i
    }
    return total
}

fn main() {
    var a = go sum(0, 500000)
    var b = go sum(500000, 1000000)

    println(a.await() + b.await()) // 499999500000
}
```

### Tagged unions and errors

```js
// shape.n
errdef NEGATIVE_SIZE 'size is negative'

type shape = union{
    f64 circle
    (f64, f64) rect
}

fn area(shape s):f64! {
    return match s {
        is shape.circle r -> 3.14159 * r * r
        is shape.rect (w, h) -> {
            if w < 0.0 || h < 0.0 {
                throw NEGATIVE_SIZE
            }
            w * h
        }
    }
}

fn main() {
    var a = area(shape.rect(3.0, 4.0)) catch err {
        println(err.msg())
        return
    }
    println(a) // 12.000000
}
```

### HTTP server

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

More examples are in [tests/features/cases](tests/features/cases).

## Benchmarks

Portable assembly, with the same algorithm in every language. For π, the C version uses NEON intrinsics and the Rust version uses `std::simd`.

| | Nax asm | Rust | C | Go |
|---|---:|---:|---:|---:|
| Fibonacci(45) | **482 ms** | 539 ms | 552 ms | 825 ms |
| π, 1 billion iterations | **139 ms** | 216 ms | 204 ms | 295 ms |

`.n` programs, with the garbage collector and coroutines.

| | Nax | Go |
|---|---:|---:|
| HTTP server | **104,000 req/s** | 90,000 req/s |
| 1 million coroutines, creation time | **559 ms** | 1,035 ms |
| 1 million coroutines, peak memory | **969 MB** | 2,580 MB |
| 100 million C function calls | **73 ms** | 2,178 ms |

Measured on Linux arm64, Apple M4. The source code and the versions are in the [benchmark repository](https://github.com/nature-lang/benchmark).

## Documentation

- [Get started](https://naxlang.org/docs/get-started)
- [Syntax](https://naxlang.org/docs/syntax)
- [Standard library](https://naxlang.org/stds/co)

## Contributing

See [DEVELOPMENT.md](DEVELOPMENT.md) for building Nax from source and running the tests, and the [contribution guide](https://naxlang.org/docs/contribute) for how to submit changes.

## License

The compiler and the runtime are licensed under the [Apache License 2.0](LICENSE-APACHE). Nax source files (`.n` and `.x`), including the standard library, are licensed under the [MIT License](LICENSE-MIT).

Nax was formerly known as Nature.
