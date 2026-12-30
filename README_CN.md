<p align="center"><img src="nls/assets/nax-lang-icon.svg" width="120" alt="Nax logo"></p>

<h1 align="center">Nax</h1>

<p align="center">
  <b>自带可移植汇编的系统编程语言</b><br>
  SIMD 只写一次，NEON、SSE、AVX2、AVX-512 都能跑。<br>
  其余代码用同一门语言写：可以带 GC 和协程，也可以完全没有运行时。
</p>

<p align="center">
  <a href="https://github.com/naxlang/nax/releases"><img src="https://img.shields.io/github/v/release/naxlang/nax?label=release" alt="Latest release"></a>
  <a href="https://github.com/naxlang/nax/actions/workflows/test.yml"><img src="https://github.com/naxlang/nax/actions/workflows/test.yml/badge.svg?branch=master" alt="Tests"></a>
  <a href="https://github.com/naxlang/nax"><img src="https://img.shields.io/github/stars/naxlang/nax?style=flat" alt="GitHub stars"></a>
</p>

<p align="center">
  <a href="https://naxlang.org/cn">官网</a> ·
  <a href="https://naxlang.org/cn/playground"><b>在线试用</b></a> ·
  <a href="https://naxlang.org/cn/docs/get-started">快速开始</a> ·
  <a href="https://naxlang.org/cn/docs/syntax">语法文档</a> ·
  <a href="README.md">English</a>
</p>

## 同样 46 个界面，帧率 4.7 倍

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/images/frames-dark.svg">
    <img src="docs/images/frames-light.svg" width="720" alt="画 10,000 帧所需时间：Nax 0.50 秒，Rust 2.30 秒">
  </picture>
</p>

[CPUI](https://github.com/DEEIX-AI/cpui) 是用 Rust 写的 UI 库，[CPUI-X](https://github.com/weiwenhao/cpui-x) 把它带到了 Nax。我们用两边逐行写了同样的 46 个界面，包括表格、编辑器、图表和对话框：

| | CPUI (Rust) | CPUI-X (Nax) | |
|---|---:|---:|---:|
| 帧率，Apple M4 | 4,340 FPS | **20,200 FPS** | **4.7×** |
| 帧率，Core i5-10500 | 1,700 FPS | **7,910 FPS** | **4.7×** |
| 启动时间 | 8.7 ms | **4.0 ms** | 2.2× |
| 60 FPS 时的 CPU 占用 | 10.2% | **5.1%** | 2.0× |
| 完整编译 | 39.8 s | **1.0 s** | 40× |

<sub>未注明的均为 Apple M4。<a href="https://github.com/weiwenhao/cpui-x/tree/main/benchmark">测试方法和完整结果</a></sub>

CPUI-X 里只有不到 7% 的代码是汇编，用在真正需要的循环里，其余都是普通的 Nax 代码。同一门语言，一条命令全部编译。

[Nacoo](https://github.com/weiwenhao/nacoo) 是基于 CPUI-X 的一个完整 macOS 启动器，程序 3.7 MB，打开时占用 11.8 MB 内存，`nax build` 只要 1.1 秒：

<p align="center"><a href="https://github.com/weiwenhao/nacoo"><img src="https://raw.githubusercontent.com/weiwenhao/nacoo/main/docs/images/launcher.jpg" width="720" alt="Nacoo，用 Nax 写的 macOS 启动器"></a></p>

## 安装

macOS 和 Linux：

```sh
curl -fsSL https://raw.githubusercontent.com/naxlang/nax/master/INSTALL.sh | bash
```

也可以从 [releases](https://github.com/naxlang/nax/releases) 下载安装包，把 `nax` 文件夹移到 `/usr/local/`，再把 `/usr/local/nax/bin` 加入 `PATH`。

```js
// hello.n
fn main() {
    println('hello nax')
}
```

```sh
nax build -o hello hello.n && ./hello
```

## 只写一次的汇编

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

变量有类型，寄存器分配和调用约定由编译器处理。这一条 `VMUL` 在不同 CPU 上会编译成各自最合适的指令：

| arm64 NEON | amd64 SSE | amd64 AVX2 | amd64 AVX-512 |
|:---:|:---:|:---:|:---:|
| 4 × `fmul.4s` | 4 × `mulps xmm` | 2 × `vmulps ymm` | 1 × `vmulps zmm` |

调用它只需要一个 import，不用构建脚本，不用 intrinsics 头文件，也不用第二套工具链：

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

需要 Nax 还没有的指令？用 `inst` 自己定义，用起来和内置指令一样。

## 一门语言，两种模式

运行方式由文件后缀决定，两种文件可以互相 import。

| | `.n` | `.x` |
|---|---|---|
| 内存 | GC 自动管理 | 通过分配器自己管理 |
| 运行时 | 协程、channel、异步 IO | 无 |
| hello world 体积，macOS arm64 | 166 KB | 59 KB |
| 适合 | 服务端、工具、应用 | 引擎、UI、热点循环 |

先用 `.n` 写。哪个循环需要榨干 CPU，就只把那个循环挪到 `.x`，其他代码不用动。

用 `.n` 写一个 JSON API，只靠标准库：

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

## 还有这些

- **独立的编译器。** 代码生成、汇编器和 ELF、Mach-O、COFF/PE 链接器都是自己的，不依赖 LLVM。
- **一个参数完成交叉编译。** `nax build --target linux_arm64 main.n`。支持 Linux（amd64、arm64、riscv64）、macOS（amd64、arm64）和 Windows（amd64）。
- **调用 C 没有额外开销。** 函数遵循系统 ABI，调用 C 就是一次普通调用，也可以链接任何语言编译的静态库。
- **不会漏掉的错误处理。** `T!` 表示函数可能出错，编译器要求调用方用 `catch` 处理，或者继续向上抛。
- **现代的类型系统。** 泛型、枚举、tagged union、接口、可空类型和模式匹配。
- **卫生宏。** 宏的函数体就是在编译器里运行的普通代码。
- **工具齐全。** 测试直接写在源码里，用 `nax test` 运行；`nax fmt` 格式化，`npkg` 管理包，`nls` 提供编辑器支持。

## 性能

可移植 asm。各语言使用相同的算法，其中 π 的 C 版用 NEON intrinsics，Rust 版用 `std::simd`：

| | Nax asm | Rust | C | Go |
|---|---:|---:|---:|---:|
| Fibonacci(45) | **482 ms** | 539 ms | 552 ms | 825 ms |
| π，10 亿轮 | **139 ms** | 216 ms | 204 ms | 295 ms |

`.n` 模式，带 GC 和协程：

| | Nax | Go |
|---|---:|---:|
| HTTP 服务 | **104,000 req/s** | 90,000 req/s |
| 创建 100 万个协程 | **559 ms** | 1,035 ms |
| 100 万个协程的内存峰值 | **969 MB** | 2,580 MB |
| 调用 C 函数 1 亿次 | **73 ms** | 2,178 ms |

<sub>Apple M4 上的 Linux arm64。<a href="https://github.com/nature-lang/benchmark">源码、版本和测试方法</a></sub>

## 用 Nax 写的项目

- [CPUI-X](https://github.com/weiwenhao/cpui-x)：纯 CPU 渲染的原生桌面 UI 库，支持 macOS、Linux 和 Windows
- [Nacoo](https://github.com/weiwenhao/nacoo)：macOS 启动器，支持剪贴板历史、文件搜索和 emoji
- [NaxUI](https://github.com/wzzc-dev/naxui)：GPU 渲染的声明式 UI 框架
- [parker](https://github.com/weiwenhao/parker)：把文件夹打包成轻量容器，单个文件直接运行
- [llama.n](https://github.com/weiwenhao/llama.n)：单文件实现的 Llama 2 推理
- [dbdriver](https://github.com/weiwenhao/dbdriver)：MySQL、PostgreSQL 和 Redis 驱动
- [emoji-api](https://github.com/weiwenhao/emoji-api)：RESTful API 示例，可以直接拿来当起点
- [tetris](https://github.com/weiwenhao/tetris)：基于 raylib 的俄罗斯方块

你也写了一个？提个 PR 加到这里。

## 参与进来

编译器和运行时用纯 C 实现，依赖很少，读得懂，几分钟就能编完，也容易改。可以从[开发指南](DEVELOPMENT.md)和[贡献指南](https://naxlang.org/cn/docs/contribute)开始。接下来要做的是 C 目标和 WASM 3.0 目标。

**如果你也希望汇编能写得这么舒服，给 Nax 点个 ⭐ 吧。** 这能让更多人看到它。

## 许可证

编译器和运行时使用 [Apache License 2.0](LICENSE-APACHE)。标准库等 Nax 源码文件（`.n` 和 `.x`）使用 [MIT License](LICENSE-MIT)。

<sub>Nax 原名 Nature，2026 年 10 月更名。</sub>
