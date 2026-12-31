# Nax 编程语言

渐进式通用编程语言，从 GC 到可移植汇编，从应用开发到系统编程，以简洁优雅的方式构建高性能、跨平台软件。

<p>
<a href="https://github.com/naxlang/nax/releases"><picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/github/release/naxlang/nax.svg?variant=ghost&amp;font=geist-mono&amp;padX=0&amp;mode=dark&amp;label=RELEASE&amp;logo=lu:Tag&amp;valueColor=60A5FA"><img alt="Release" src="https://shieldcn.dev/github/release/naxlang/nax.svg?variant=ghost&amp;font=geist-mono&amp;padX=0&amp;mode=light&amp;label=RELEASE&amp;logo=lu:Tag&amp;valueColor=2563EB"></picture></a>&nbsp;&nbsp;&nbsp;
<a href="https://github.com/naxlang/nax/actions/workflows/test.yml"><picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/github/ci/naxlang/nax.svg?variant=ghost&amp;font=geist-mono&amp;padX=0&amp;mode=dark&amp;label=CI&amp;workflow=test.yml&amp;branch=master&amp;valueColor=4ADE80"><img alt="CI" src="https://shieldcn.dev/github/ci/naxlang/nax.svg?variant=ghost&amp;font=geist-mono&amp;padX=0&amp;mode=light&amp;label=CI&amp;workflow=test.yml&amp;branch=master&amp;valueColor=16A34A"></picture></a>&nbsp;&nbsp;&nbsp;
<a href="https://github.com/naxlang/nax"><picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/github/stars/naxlang/nax.svg?variant=ghost&amp;font=geist-mono&amp;padX=0&amp;mode=dark&amp;label=STARS&amp;logo=lu:Star&amp;valueColor=FB923C"><img alt="Stars" src="https://shieldcn.dev/github/stars/naxlang/nax.svg?variant=ghost&amp;font=geist-mono&amp;padX=0&amp;mode=light&amp;label=STARS&amp;logo=lu:Star&amp;valueColor=EA580C"></picture></a>&nbsp;&nbsp;&nbsp;
<a href="#安装"><picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/badge/macOS.svg?variant=ghost&amp;font=geist-mono&amp;padX=0&amp;mode=dark&amp;logo=apple"><img alt="macOS" src="https://shieldcn.dev/badge/macOS.svg?variant=ghost&amp;font=geist-mono&amp;padX=0&amp;mode=light&amp;logo=apple"></picture></a>&nbsp;&nbsp;&nbsp;
<a href="#安装"><picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/badge/Linux.svg?variant=ghost&amp;font=geist-mono&amp;padX=0&amp;mode=dark&amp;logo=linux"><img alt="Linux" src="https://shieldcn.dev/badge/Linux.svg?variant=ghost&amp;font=geist-mono&amp;padX=0&amp;mode=light&amp;logo=linux"></picture></a>&nbsp;&nbsp;&nbsp;
<a href="#安装"><picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/badge/Windows.svg?variant=ghost&amp;font=geist-mono&amp;padX=0&amp;mode=dark&amp;logo=lu:Grid2X2"><img alt="Windows" src="https://shieldcn.dev/badge/Windows.svg?variant=ghost&amp;font=geist-mono&amp;padX=0&amp;mode=light&amp;logo=lu:Grid2X2"></picture></a>&nbsp;&nbsp;&nbsp;
<a href="https://x.com/nax_lang"><picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/badge/%40nax__lang.svg?variant=ghost&amp;font=geist-mono&amp;padX=0&amp;mode=dark&amp;logo=x"><img alt="X: @nax_lang" src="https://shieldcn.dev/badge/%40nax__lang.svg?variant=ghost&amp;font=geist-mono&amp;padX=0&amp;mode=light&amp;logo=x"></picture></a>&nbsp;&nbsp;&nbsp;
<a href="README.md"><picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/badge/English.svg?variant=ghost&amp;font=geist-mono&amp;padX=0&amp;mode=dark&amp;logo=lu:Languages"><img alt="English" src="https://shieldcn.dev/badge/English.svg?variant=ghost&amp;font=geist-mono&amp;padX=0&amp;mode=light&amp;logo=lu:Languages"></picture></a>
</p>

## 基准测试

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/benchmark-cn-dark.svg">
  <img src="docs/images/benchmark-cn-light.svg" width="100%" alt="Nax 与 Rust、C、Go、Node.js 的性能对比">
</picture>

<sub>测试环境：Apple M4。数据来源：<a href="https://github.com/weiwenhao/cpui-x/tree/main/benchmark">CPUI-X</a>、<a href="https://github.com/nature-lang/benchmark">benchmark</a></sub>

## 代码示例

### X 模式

```js
import allocator.arena

type track_t = struct {
    [f32;1024] samples
    i64 len
}

asm amplify(ptr<track_t> t, i64 n) {
    i64 R0 = 0 // R0 直接映射到物理寄存器
loop:
    f32x16 v = VLD [t + R0 * 4]
    v = VADD v, v // v 作为变量正常参与寄存器分配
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

### N 模式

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

## 特性

- 纯自研编译器，不依赖 LLVM，编译速度极快，支持跨平台交叉编译
- 可移植、可维护、可扩展汇编，支持变量与寄存器混用、最高 512 位 SIMD，可按 CPU 架构自定义指令集
- 混合运行模式，N 模式 GC+协程，X 模式无 GC 手动管理内存，N 和 X 原生通信支持
- N 模式内置高性能 GC 与内存分配器，具有非常短暂的 STW
- N 模式内置高性能共享栈协程(百万 QPS)，内置并发原语 `go`、`future`、`channel`、`select`
- 完善的类型系统，支持 generics、enum、tagged union、interface、nullable(`?`)、errable(`!`)
- `test` 作为一等公民，直接在源码文件中编写测试，内置包管理 `npkg`
- 卫生宏/无损耗调用 C/基于 libuv 的高性能 IO/内置常用数据结构与标准库/静态链接部署简单等等

## 项目

- [Nacoo](https://github.com/weiwenhao/nacoo)：基于 CPUI-X 的 macOS 原生启动器，程序体积 3.7 MB，运行内存 11.8 MB，全量编译 1.1 s
- [CPUI-X](https://github.com/weiwenhao/cpui-x)：纯 CPU 绘制的跨平台原生桌面 UI 库，46 个界面平均 20,200 FPS
- [NaxUI](https://github.com/wzzc-dev/naxui)：原生 GPU 绘制的声明式 UI 框架，支持桌面与 Web
- [Dbdriver](https://github.com/weiwenhao/dbdriver)：MySQL / PostgreSQL / Redis 数据库驱动
- [API Framework](https://github.com/weiwenhao/emoji-api)：RESTful API 示例，亦可作为 API 框架使用
- [Llama.n](https://github.com/weiwenhao/llama.n)：Llama 2 模型推理实现
- [Tetris Game](https://github.com/weiwenhao/tetris)：俄罗斯方块游戏，适用于 macOS
- [Playground Server](https://github.com/weiwenhao/playground)：Playground 服务端 API 实现

## 安装

```sh
curl -fsSL https://naxlang.org/install | bash
```

安装完成后重新打开终端，运行 `nax -v` 查看版本，运行 `nax -h` 查看帮助：

```sh
> nax -v
nax v0.8.0 - release build 2026-12-30
```

安装包可在 [Releases](https://github.com/naxlang/nax/releases) 下载，安装步骤见[快速开始](https://naxlang.org/cn/docs/get-started)。

## 文档

- [快速开始](https://naxlang.org/cn/docs/get-started)
- [X 模式语法](https://naxlang.org/cn/docs/x-syntax)
- [N 模式语法](https://naxlang.org/cn/docs/syntax)
- [标准库文档](https://naxlang.org/cn/stds/co)
- [Playground](https://naxlang.org/cn/playground)
- [语法示例](https://github.com/naxlang/nax/tree/master/tests/features/cases)
- [从源码构建](DEVELOPMENT.md)

## 社区推荐

<table>
<tr>
<td width="200" align="center"><a href="https://linux.do/"><img src="docs/images/friend-linuxdo.png" height="56" alt="LINUX DO"></a></td>
<td><b><a href="https://linux.do/">LINUX DO</a></b>：「新的理想型社区」，社区文化是真诚、友善、团结、专业。</td>
</tr>
<tr>
<td width="200" align="center"><a href="https://www.v2ex.com/"><img src="docs/images/friend-v2ex.png" height="56" alt="V2EX"></a></td>
<td><b><a href="https://www.v2ex.com/">V2EX</a></b>：创意工作者的社区，讨论编程、设计、硬件、游戏等话题。</td>
</tr>
</table>

## 许可证

编译器和 runtime 使用 [Apache License 2.0](LICENSE-APACHE)，标准库等 Nax 源码文件使用 [MIT License](LICENSE-MIT)。
