<p align="center"><img src="nls/assets/nax-lang-icon.svg" width="120" alt="Nax logo"></p>

# nax 编程语言
  
通用系统型编程语言与编译器，期望用**简洁优雅**的方式构建高性能、安全可靠、跨平台软件。

## 特性

- 轻量、简洁、一致性的语法设计，轻松掌握并快速上手使用
- 强类型、静态分析与编译、内存安全，用 errdef 与 catch 把错误当作值来处理，轻松编写安全可靠的软件
- 内置并发原语 go/future/channel/select
- 完善的类型系统，支持 generics、enum、tagged union、interface、nullable(?)、errable(!)
- 直接编译为目标平台的机器码，不依赖 LLVM，并支持交叉编译
- 部署简单，高效编译，内置各目标平台的 sysroot，并静态链接第三方运行时
- 高性能 C FFI 实现，无性能损耗调用 C 标准库函数
- 高性能 GC 实现，具有非常短暂的 STW (Stop The World)
- 通过文件后缀选择运行模式，`.n` 文件使用 GC，`.x` 文件不使用 GC 和 runtime，通过分配器管理内存
- 高性能内存分配器实现，参考 tcmalloc
- 高性能共享栈协程实现，每秒能够进行数百万次的协程切换
- 基于 libuv 实现的高性能 IO
- 纯 C 实现的高性能 runtime 和编译器
- 内置数据结构 vec/string/map/set/tup 和常用标准库实现
- test 是一等公民，直接在源码文件中编写测试
- 集中式包管理系统 npkg
- 编辑器 lsp 支持
  
## 概况

> nax 原名 nature，现已更名为 nax。

nax 编程语言已经达到早期可用版本，核心语法已添加完成。`.x` 文件不使用 GC 的运行模式已完成第一版。待完成的关键特性有 LLM 编码适配、C target 和 WASM 3.0 target。

当前版本编译目标架构包含 linux_amd64、linux_arm64、linux_riscv64、darwin_amd64、darwin_arm64、windows_amd64。

nax 包含一组测试用例和标准库用来测试基本功能和语法的可用性，包含一组中小型项目测试整体可用性，还未经过大型的项目测试。
 
官网 https://naxlang.org/cn

## 安装  
  
从 [releases](https://github.com/naxlang/nax/releases) 中下载并解压 nax 安装包(注意权限是否正确)。将解压后的 nax 文件夹移动到 `/usr/local/` 下，并将 `/usr/local/nax/bin` 目录加入到系统环境变量。 

> 如果需要安装到其他目录中需要手动设置 NAX_ROOT 环境变量到对应目录

运行 `nax -v` 命令查看版本，运行 `nax -h` 命令查看帮助

```sh
> nax -v
nax vx.x.x - release build 1970-01-01
```

创建一个 main.n 文件  
  
```js  
import fmt  
  
fn main() {  
    fmt.printf('hello nax')
}  
```

编译并执行 
  
```sh  
> nax build main.n && ./main  

hello nax
```

在支持的主机上交叉编译 Windows x64 控制台程序：

```sh
nax build --target windows_amd64 main.n
```

这会使用 nax 内置的 COFF/PE 链接器和自带的 Windows sysroot 生成 `main.exe`，最终用户的构建过程不需要 Clang、LLD、MSVC、Windows SDK、MinGW 或 Zig。

## 运行模式

nax 有两种运行模式，通过文件后缀区分，`.n` 文件包含 GC，整个运行时都在协程调度中，大多数应用场景都使用该模式，`.x` 文件则不使用 GC 和协程，需要手动管理内存分配，适用于高性能应用场景。

`.n` 和 `.x` 可以相互 import，`.n` 可以直接调用 `.x` 中的函数，`.x` 调用 `.n` 则只能通过 go 启动协程，go 返回的 future 用于 `.n` 与 `.x` 之间的通信。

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
    fu.deinit() // .x 中的 future 需要手动释放
    println(total) // 5050
}
```

`.x` 还支持内联 `asm` 函数。`inst` 通过机器码编码定义自定义指令，每个目标平台一份定义，`asm` 函数中可以像普通指令一样使用。

```js
// main.x
// inst defines an instruction by its machine encoding, one definition per target.
#target arm64
inst INC1(reg x):(reg r) -> {
    // add r, x, #1
    return 0x91000400 | (x.id << 5) | r.id
}

#target amd64
inst INC1(reg64 x):(reg64 r) -> {
    // mov r, x; inc r
    u8 rex1 = (0x48 | ((x.id >> 3) << 2) | (r.id >> 3)) as u8
    u8 modrm1 = (0xc0 | ((x.id & 7) << 3) | (r.id & 7)) as u8
    u8 rex2 = (0x48 | (r.id >> 3)) as u8
    u8 modrm2 = (0xc0 | (r.id & 7)) as u8
    return [rex1, 0x89, modrm1, rex2, 0xff, modrm2]
}

#target riscv64
inst INC1(reg x):(reg r) -> {
    // addi r, x, 1
    return (1 << 20) | (x.id << 15) | (r.id << 7) | 0x13
}

asm add_one(i64 a, i64 b): i64 {
    r = ADD a, b
    r = INC1 r
    RET r
}

fn main() {
    println(add_one(20, 21)) // 42
}
```

## 文档  

快速开始 https://naxlang.org/cn/docs/get-started

语法文档 https://naxlang.org/cn/docs/syntax

标准库文档 https://naxlang.org/cn/stds/co

在线试用 https://naxlang.org/cn/playground


## 示例

mysql/postgresql/redis 驱动 https://github.com/weiwenhao/dbdriver

sqlite 驱动 https://github.com/weiwenhao/nature-sqlite

API 框架 https://github.com/weiwenhao/emoji-api

轻量级容器打包工具与运行时 https://github.com/weiwenhao/parker

Llama2 推理模型实现 https://github.com/weiwenhao/llama.n

基于 raylib 实现的俄罗斯方块 https://github.com/weiwenhao/tetris

Nax WebView 库 https://github.com/wzzc-dev/nature-webview

更多语法示例 https://github.com/naxlang/nax/tree/master/tests/features/cases

## 设计理念

nax 编程语言是一款轻量简单，易于学习的编程语言，在设计理念和 runtime 架构上参考了 golang。

nax 在语法设计上注重内存安全，有着完善的类型系统支持以及方便的错误处理方式，以文件（或用 `mod` 声明的目录）作为 module 单位，采用基于 package.toml 的集中式包管理方式。

nax 原生支持并发原语 go+select+channel，在高并发 IO 应用上有着非常优秀的并发表现。正式版本发布时性能将会得到进一步提升。

nax 有着完全自研的编译器、汇编器、链接器，这让 nax 更加灵活可控，源码简单且没有复杂的第三方依赖，可以轻松地参与贡献，并根据语言和技术发展进行高度定制与优化。

得益于简单的语法设计、自动化内存管理、编译时静态分析等特性，带来了极低的编码负担，使得 nax 编程语言非常适合 AI 编码及编程新手使用。

nax 作为通用编程语言，基于现有的语言特性和标准库实现，可以用于 WEB 开发、命令行程序、数据库、网络中间件、容器系统、IOT 设备、编程教学、操作系统、游戏引擎与游戏开发等各种领域。

## 基准测试

https://github.com/nature-lang/benchmark

Linux Ubuntu 虚拟机（内核版本 6.17.8，aarch64 架构, Mac M4 芯片, 9 核, 8G）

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


## 贡献指南

部署指南 https://github.com/naxlang/nax/blob/master/DEVELOPMENT.md

贡献指南 https://naxlang.org/cn/docs/contribute



## License  
  
本项目的编译器前端、后端、runtime 等项目源码受 Apache License (Version 2.0) 保护。当前项目中包含的 nax 源码文件(.n 和 .x) 如标准库等使用 MIT 许可证。