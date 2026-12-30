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

Nax 是一门静态类型的通用编程语言，直接编译为机器码。程序可以使用 GC 和协程，也可以不带运行时、自行管理内存。汇编是语言的一部分，同一份汇编源码可以编译到不同架构。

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

寄存器分配和调用约定由编译器处理。上面的 `VMUL` 会编译为：

| arm64 NEON | amd64 SSE | amd64 AVX2 | amd64 AVX-512 |
|:---:|:---:|:---:|:---:|
| 4 × `fmul.4s` | 4 × `mulps xmm` | 2 × `vmulps ymm` | 1 × `vmulps zmm` |

## 特性

- **可移植汇编**：`asm` 函数使用带类型的变量和统一的指令集，支持 arm64、amd64 和 riscv64，在 arm64 和 amd64 上支持 128 到 512 位的 SIMD 向量。`inst` 用于定义新的机器指令。
- **两种运行模式**：`.n` 文件使用 GC 和协程；`.x` 文件没有 GC 和运行时，通过分配器管理内存。两者可以互相导入。
- **并发**：提供 `go`、future、channel 和 `select`，基于共享栈协程和异步 IO。
- **类型系统**：支持泛型、枚举、tagged union、接口、可空类型（`T?`）和模式匹配。
- **错误处理**：错误是值。可能出错的函数返回 `T!`，调用方必须用 `catch` 处理，或继续向上传递。
- **C 互操作**：函数遵循系统 ABI，调用 C 函数没有额外开销，可以直接链接静态库。
- **宏**：在编译期执行的卫生宏。
- **原生工具链**：内置汇编器和 ELF、Mach-O、COFF/PE 链接器，支持交叉编译，不依赖 LLVM。
- **开发工具**：测试、代码格式化、包管理器（`npkg`）和语言服务器（`nls`）。

## 安装

macOS 和 Linux：

```sh
curl -fsSL https://raw.githubusercontent.com/naxlang/nax/master/INSTALL.sh | bash
```

也可以从 [Releases](https://github.com/naxlang/nax/releases) 下载安装包，将 `nax` 目录移动到 `/usr/local/`，并把 `/usr/local/nax/bin` 加入 `PATH`。

## 使用

创建 `main.n`：

```js
fn main() {
    println('hello nax')
}
```

```sh
nax build main.n && ./main                # 编译并运行
nax build --target linux_arm64 main.n     # 交叉编译
nax test main.n                           # 运行文件中的测试
```

支持的目标平台：`linux_amd64`、`linux_arm64`、`linux_riscv64`、`darwin_amd64`、`darwin_arm64`、`windows_amd64`。

## 示例

### 并发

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

### Tagged union 与错误处理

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

### HTTP 服务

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

更多示例见 [tests/features/cases](tests/features/cases)。

## 性能测试

可移植汇编，各语言使用相同的算法。计算 π 时，C 使用 NEON intrinsics，Rust 使用 `std::simd`。

| | Nax asm | Rust | C | Go |
|---|---:|---:|---:|---:|
| Fibonacci(45) | **482 ms** | 539 ms | 552 ms | 825 ms |
| 计算 π，10 亿次迭代 | **139 ms** | 216 ms | 204 ms | 295 ms |

`.n` 程序，使用 GC 和协程。

| | Nax | Go |
|---|---:|---:|
| HTTP 服务 | **104,000 req/s** | 90,000 req/s |
| 100 万协程，创建时间 | **559 ms** | 1,035 ms |
| 100 万协程，内存峰值 | **969 MB** | 2,580 MB |
| 1 亿次 C 函数调用 | **73 ms** | 2,178 ms |

测试环境为 Apple M4 上的 Linux arm64，源码和版本见 [benchmark 仓库](https://github.com/nature-lang/benchmark)。

## 文档

- [快速开始](https://naxlang.org/cn/docs/get-started)
- [语法](https://naxlang.org/cn/docs/syntax)
- [标准库](https://naxlang.org/cn/stds/co)

## 参与贡献

从源码构建和运行测试见 [DEVELOPMENT.md](DEVELOPMENT.md)，提交改动见[贡献指南](https://naxlang.org/cn/docs/contribute)。

## 许可证

编译器和运行时使用 [Apache License 2.0](LICENSE-APACHE)，Nax 源码文件（`.n` 和 `.x`，包括标准库）使用 [MIT License](LICENSE-MIT)。

Nax 原名 Nature。
