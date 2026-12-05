# lux-communication / codec

消息怎样变成给别的进程的字节：编码的接口和运行时注册表（组件 `codec`），以及两种线上格式的实现
（组件 `codec_protobuf`、`codec_flatbuffers`）。

| 组件 | 内容 | 依赖 | CMake 选项 |
|------|------|------|-----------|
| `codec` | 接口：一个编码是什么（`Codec`）、两个端点用哪一个（`choose`）、进程在运行时填写的表（`Registry.hpp`） | lux-cxx（`compile_time`，只有头文件） | 总是构建 |
| `codec_protobuf` | protobuf：内置消息的 `.proto` 和转换，为自己的消息生成它们的 CMake 函数 | `codec`、`builtin_msgs`、protobuf；构建时 protoc 和 lux-cxx 的反射生成器 | `LUX_COMMUNICATION_CODEC_PROTOBUF`（默认 ON） |
| `codec_flatbuffers` | flatbuffers：同上 | `codec`、`builtin_msgs`、flatbuffers；构建时 flatc 和 lux-cxx 的反射生成器 | `LUX_COMMUNICATION_CODEC_FLATBUFFERS`（默认 OFF） |

`node` 只链接 `codec`，不认识任何格式。程序要哪种格式，就链接那个库并在启动时**注册**一次。两个选项互不相关，可以都开、都关。

什么时候需要线上格式：

- 同一台机器的进程之间——不需要。消息结构体自带的编码（组件 `message`）最快，也不要任何库。
- 跨机器、两端是同一个构建——不需要，自带的编码照样可用。
- 跨机器、两端的构建可能不同（不同的版本、编译器、平台）——需要。自带编码的布局指纹对不上时两端不连接，线上格式让它们仍能互通。
- 要和不用这个库的程序交换数据、或把消息存成文件——用格式的转换（见[单独使用转换](#单独使用转换)）。

---

## 用法

```cmake
find_package(lux-communication REQUIRED COMPONENTS node builtin_msgs codec_protobuf)
target_link_libraries(app PRIVATE
    lux::communication::node
    lux::communication::builtin_msgs
    lux::communication::codec_protobuf)     # 需要哪种格式链接哪种
```

```cpp
#include <lux/communication/Node.hpp>
#include <lux/communication/builtin_msgs/sensor_msgs/imu_stamped.st.h>
#include <lux/communication/codec/protobuf.hpp>

using namespace lux::communication;

int main()
{
    codec::registerProtobuf();          // 创建端点之前；先注册的格式优先

    NodeOptions opts;
    opts.reach = Reach::Network;
    Node node("imu_driver", Domain::defaultDomain(), opts);
    auto pub = node.createPublisher<builtin_msgs::sensor_msgs::ImuStampedS>("imu");
    // ...
}
```

注册做两件事：把格式的编号和名字告诉注册表（`registerFormat`），再把这种格式对每条内置消息的编解码函数登记进去（`bind`）。
之后 `node` 创建端点时从表里查到它们，和类型自带的编码一起公布；两端用哪一种的规则见
[node/README.md](../node/README.md#跨进程跨机器)。端点可以用 `PublisherOptions::encodings` / `SubscriberOptions::encodings`
限定自己用哪些格式（`codec::kProtobuf`、`codec::kFlatbuffers`）。

自己的消息还要调用它们自己生成的注册函数（见[自己的消息](#自己的消息)）。

---

## 选哪种格式

| | protobuf | flatbuffers |
|---|----------|-------------|
| 头文件 / 注册函数 / 编号 | `codec/protobuf.hpp` / `registerProtobuf()` / `codec::kProtobuf`（2） | `codec/flatbuffers.hpp` / `registerFlatbuffers()` / `codec::kFlatbuffers`（3） |
| 两端的消息定义不同 | 仍能互通（按字段号；增减字段可以）；编码标识不带指纹 | 不连接：编码标识里带 `.fbs`（及其包含的文件）内容的哈希，两端必须完全相同 |
| 发送 | 结构体 → protobuf 对象 → 字节 | 结构体 → 缓冲（从后往前构建）→ 拷出 |
| 接收 | 字节 → protobuf 对象 → 结构体 | 校验缓冲 → 直接读成结构体 |
| 每个线程留着的内存 | 发送、接收各一个 protobuf 对象（图像各留一帧） | 发送一个构建缓冲（所有消息共用） |
| 模式的包名 | 结构体的命名空间：`lux.communication.builtin_msgs.sensor_msgs.Imu` | 命名空间后加 `fbs`：`lux.communication.builtin_msgs.sensor_msgs.fbs.Imu` |
| 安装的模式文件 | `share/lux-communication/codec_protobuf/protos/` | `share/lux-communication/codec_flatbuffers/fbs/` |

**结论**（数据见[各种编码的开销](#各种编码的开销)）：同一台机器上用结构体自带的字节（默认如此）；**跨机器传图像优先 flatbuffers**
（读端省一次整帧拷贝和一帧内存，端到端快 10%–15%）；**两端版本可能不一致时用 protobuf**。两种都注册时，同机仍走自带的字节，
跨机用发布者先注册的那种。

---

## 单独使用转换

转换不经过 `node` 也能用（存文件、和别的程序交换数据）。两种格式的形状相同：一个以**结构体类型**为键的类模板 `Converter<ST>`。

```cpp
#include <lux/communication/builtin_msgs/sensor_msgs/imu.pb_conv.h>   // 生成的：ImuS 的 protobuf 转换（连同 imu.st.h、imu.pb.h）
#include <lux/communication/builtin_msgs/sensor_msgs/imu.fb_conv.h>   // 生成的：ImuS 的 flatbuffers 转换

namespace protobuf    = lux::communication::codec::protobuf;
namespace flatbuffers = lux::communication::codec::flatbuffers;      // 库本身的命名空间写成 ::flatbuffers

protobuf::MessageOf<ImuS> pb;                // 即 sensor_msgs::Imu
protobuf::toWire(imu, pb);                   // ImuS -> Imu
protobuf::fromWire(pb, imu);

::flatbuffers::FlatBufferBuilder builder;
builder.Finish(flatbuffers::pack(builder, imu));
flatbuffers::unpack(::flatbuffers::GetRoot<flatbuffers::TableOf<ImuS>>(bytes), imu);   // 外来的字节先过 ::flatbuffers::Verifier
```

| | protobuf | flatbuffers |
|---|---|---|
| 接口（`codec/<格式>/converter.hpp`） | `Converter<ST>`：`Message`、`toWire(const ST&, Message&)`、`fromWire(const Message&, ST&)`；`MessageOf<ST>`；自由函数 `toWire` / `fromWire`；声明转换的宏 `LUX_PROTOBUF_CONVERTER` | `Converter<ST>`：`Stored`、`pack(builder, const ST&)`、`unpack(表的访问函数给出的东西, ST&)`，是表的另有 `Table`；`TableOf<ST>`；自由函数 `pack` / `unpack`；声明转换的宏 `LUX_FLATBUFFERS_CONVERTER` |
| 每条消息的转换 | 生成的 `<消息>.pb_conv.h` | 生成的 `<消息>.fb_conv.h` |
| 内置基础类型（Eigen 别名、`ImageS`）的转换 | `codec/protobuf/builtin.hpp` | `codec/flatbuffers/builtin.hpp` |

`converter.hpp` 本身不含任何内置类型；生成的 `<消息>.pb_conv.h` / `.fb_conv.h` 只在结构体（直接或经所含的消息）有这类字段时才包含 `builtin.hpp`
（于是才带上 Eigen）。

protobuf 类本身也可以直接当消息发布：给它声明消息名（`LUX_COMMUNICATION_MESSAGE_NAME(my::Imu, "my.Imu")`），再
`codec::bindProtobuf<my::Imu>("my.Imu")`。

---

## 自己的消息

消息结构体按 [message/README.md](../message/README.md) 定义（标注、字段号、规则）。每种格式一个 CMake 函数，从同样的头文件生成
`.proto` / `.fbs`、交给 protoc / flatc、再生成结构体与它们之间的转换和一个注册函数。完整的例子是 `test/user_msgs/`，
它在本仓库的构建里和安装后的外部工程里都验证过。

```cmake
find_package(lux-communication REQUIRED COMPONENTS node message codec_protobuf codec_flatbuffers)
include_component_cmake_scripts(lux::communication::message)
include_component_cmake_scripts(lux::communication::codec_protobuf)
include_component_cmake_scripts(lux::communication::codec_flatbuffers)

set(ROOT    ${CMAKE_CURRENT_SOURCE_DIR}/include)
set(HEADERS ${ROOT}/my/msgs/reading.st.h)             # 带 LUX_MSG_STRUCT 的头文件

# 结构体本身（只有头文件也可以）：生成 <name>.meta.h
add_library(my_msgs INTERFACE)
target_include_directories(my_msgs INTERFACE ${ROOT})
target_link_libraries(my_msgs INTERFACE lux::communication::message)   # 字段里有内置消息时再加 lux::communication::builtin_msgs
lux_target_add_message_meta(TARGET my_msgs INCLUDE_ROOT ${ROOT} HEADERS ${HEADERS})

# 它们的 protobuf 形式
add_library(my_msgs_protobuf STATIC)
target_link_libraries(my_msgs_protobuf PUBLIC my_msgs)
lux_target_add_protobuf_messages(
    TARGET           my_msgs_protobuf
    INCLUDE_ROOT     ${ROOT}
    HEADERS          ${HEADERS}
    REGISTER         my::msgs::registerProtobuf        # 生成的函数
    REGISTER_HEADER  my/msgs/protobuf.hpp              # 声明它的头文件（也是生成的）
)

# 它们的 flatbuffers 形式
add_library(my_msgs_flatbuffers STATIC)
target_link_libraries(my_msgs_flatbuffers PUBLIC my_msgs)
lux_target_add_flatbuffers_messages(
    TARGET           my_msgs_flatbuffers
    INCLUDE_ROOT     ${ROOT}
    HEADERS          ${HEADERS}
    REGISTER         my::msgs::registerFlatbuffers
    REGISTER_HEADER  my/msgs/flatbuffers.hpp
)
```

```cpp
#include "my/msgs/protobuf.hpp"
my::msgs::registerProtobuf();      // 注册 protobuf（连同内置消息），并登记自己的消息；创建端点之前调用
```

两个函数的参数相同：

| 参数 | 含义 |
|------|------|
| `TARGET` | 一个库；生成的代码编译进它 |
| `INCLUDE_ROOT`、`HEADERS` | 同 `lux_target_add_message_meta()` |
| `REGISTER` | 要生成的注册函数 `void ns::function()` |
| `REGISTER_HEADER`（可选） | 要生成的、声明它的头文件 |
| `BIND_ONLY`（可选） | 生成的函数只登记消息的编解码，不注册格式：给自己另写注册函数的库（手写的函数先调 `registerProtobuf()` 再调它；lux-dataset 的 `kitti_protobuf` 是这样做的） |
| `SCHEMA_ROOT`、`SCHEMAS`（可选） | 手写的模式文件（`.proto` / `.fbs`）和它们相对的目录：给不是消息结构体的类型，见下 |
| `TYPES`（可选） | 类型表（JSON）：手写类型对应哪个模式里的哪个消息；也用来引用另一组消息（那一组输出目录里的 `protobuf_types.json` / `flatbuffers_types.json`） |
| `EXPORT_MACRO`、`EXPORT_HEADER`（可选） | 目标是共享库时：导出符号用的宏和定义它的头文件（protoc 的类、转换、注册函数都用它） |
| `OUTPUT_DIR`（可选） | 默认 `<构建目录>/lux_messages/<TARGET>/<protobuf 或 flatbuffers>` |

生成的东西在 `OUTPUT_DIR` 下：`proto/`（`fbs/`）是模式文件，`include/` 是给使用者的头文件（已加进目标的接口包含路径；
protobuf 的 `.pb.cc` 也在那里，安装时排除），`*_types.json` 是这一组的类型表。不认识的参数是错误。

字段在两种格式里的样子：`std::vector<T>` 和 `std::array<T, N>` 都是变长的一列（`repeated` / `[T]`）；`std::array` 读到的不足 N 个时
其余为空值，多出来的丢弃。哪些字段类型可以用见 [message/README.md](../message/README.md#字段可以是什么)。

生成之前先检查一遍，有问题在构建输出里用结构体的话指出来，而不是让 protoc / flatc 或编译器报一个看不出原因的错：

```
[Validation] user_msgs/reading.h: user_msgs::ReadingS: field 'unnumbered' has no number: mark it LUX_MSG_FIELD(n), or LUX_MSG_SKIP if it is not part of the message
[Validation] user_msgs/reading.h: user_msgs::ReadingS: field 'nested' is a vector or an array of std::vector<int>, which is in no type table of this format
```

### 不是消息结构体的类型

只有代码才说得清的数据的类型（内置的 `ImageS`，例子里的 `GridS`）不能由字段描述，每种格式各需要三样**手写**的东西：

| | protobuf | flatbuffers |
|---|---|---|
| 模式 | 一个 `.proto`（`SCHEMA_ROOT` / `SCHEMAS`） | 一个 `.fbs`（`SCHEMA_ROOT` / `SCHEMAS`） |
| 转换 | 在一个头文件里声明：`LUX_PROTOBUF_CONVERTER(my::Grid, my::msgs::Grid);`（全局命名空间），在目标的某个源文件里定义 `Converter<my::Grid>::toWire / fromWire` | 是表的：在一个头文件里声明 `LUX_FLATBUFFERS_CONVERTER(my::Grid, my::msgs::fbs::Grid);`，在源文件里定义 `Converter<my::Grid>::pack / unpack`；也可以在头文件里直接写出特化（例子里的 `grid_fb.hpp`；flatbuffers 的 struct 只能这样） |
| 类型表里的一行（`TYPES`） | `"my::Grid": { "proto": "my.msgs.Grid", "file": "my/msgs/grid.proto", "header": "my/msgs/grid_pb.hpp" }` | `"my::Grid": { "fbs": "my.msgs.fbs.Grid", "file": "my/msgs/grid.fbs", "header": "my/msgs/grid_fb.hpp" }` |

类型表的键是反射生成器对这个 C++ 类型的拼写（带命名空间的全名；模板写成 `Eigen::Matrix<double, 3, 1>` 这样）；`header` 是声明这个转换的头文件，
生成的代码按这个路径包含它。

```cpp
// my/msgs/grid_pb.hpp
#include <lux/communication/codec/protobuf/converter.hpp>
#include "my/grid.hpp"
#include "my/msgs/grid.pb.h"
LUX_PROTOBUF_CONVERTER(my::Grid, my::msgs::Grid);       // 共享库里用 LUX_PROTOBUF_CONVERTER_EXPORTED(MY_EXPORT, ...)

// grid_pb.cpp
namespace lux::communication::codec::protobuf
{
    void Converter<my::Grid>::toWire(const my::Grid& in, Message& out)   { /* ... */ }
    void Converter<my::Grid>::fromWire(const Message& in, my::Grid& out) { /* 外来的消息：自相矛盾的转成空值 */ }
}
```

### 自己的格式

不需要改这个库：取一个 `codec::Format::User`（64）起的编号，`registerFormat()` + `bind<T>()` 即可，见
[node/README.md](../node/README.md#自己的格式) 和 `node/test/encoding_test.cpp`。

| 接口 | 位置 |
|------|------|
| `Codec`：一种编码对一个 C++ 类型的三个函数（`measure` / `write` / `read`），类型擦除成普通函数指针；`Typed<T>` 把按类型写的函数接上去 | `codec/Codec.hpp` |
| `Format`：格式的编号（8 位）。接口只认识类型自带的两种（`Native`、`Custom`）；2–63 留给随库提供的实现，64 起（`User`）给自己的格式 | `codec/Codec.hpp` |
| `EncodingId`：格式 + 指纹（56 位），随发现信息公布、随每一帧传递 | `codec/Codec.hpp` |
| `choose()`：发布者与订阅者用哪一种 | `codec/Codec.hpp` |
| `registerFormat(format, name)`：注册一种格式；注册的先后就是优先顺序 | `codec/Registry.hpp` |
| `bind<T>(message_name, codec)` / `boundCodecs<T>(message_name)`：哪个消息有哪些编码，按消息名和 C++ 类型查找 | `codec/Registry.hpp` |

---

## 注意事项

- **先注册，再创建端点**：端点在创建时定下自己提供哪些编码，之后注册的格式它不会用。注册对整个进程有效（注册表在 `codec` 这个共享库里只有一份），
  重复注册没有影响。
- **两端都要注册同一种格式**才能用它；只有一端注册时，两端退回类型自带的编码，同机照常，跨机只在构建一致时可用。
- **flatbuffers 要求两端的 `.fbs` 完全相同**：消息的定义有任何不同，两端都不会选它（编码标识里的指纹不同）。版本可能不一致的系统之间用 protobuf。
- **protobuf 按字段号互通**：已经发布的消息不要改已有字段的号（字段号就是结构体里 `LUX_MSG_FIELD(n)` 的 n）。
- **外来的字节不被信任**：protobuf 解析失败、flatbuffers 校验失败的消息被拒绝；通过了的消息里自相矛盾的部分
  （形状和像素数对不上的图像、大小溢出的矩阵）转成空值。手写的转换也要这样做。
- **格式库在链接上依赖 `builtin_msgs`**：`registerProtobuf()` / `registerFlatbuffers()` 会登记全部内置消息。头文件上不依赖：
  不含内置字段的消息，生成的代码不包含 `builtin.hpp`，也就不需要 Eigen 的头文件。
- **生成的转换头文件**（`<消息>.pb_conv.h`、`<消息>.fb_conv.h`）要单独包含：消息的 `.st.h` 不带它们。
- 构建时需要 lux-cxx 的反射生成器，以及 protoc / flatc；构建出来的库不需要反射生成器。交叉编译见 [message/README.md](../message/README.md#交叉编译)。

---

## 手写的与生成的

| | 手写（在源码树里） | 构建时生成（在构建目录里） |
|---|---|---|
| protobuf | `protobuf/proto/`：10 个基础类型的 `.proto`（`Matrix4` 为 16 个值，按行）；`protobuf/include/.../builtin.hpp`、`protobuf/src/`：它们的转换（7 个定长 Eigen 类型共用 `fixed_eigen.cpp` 里的一对函数模板）；`protobuf/cmake/builtin_types.json`：哪个 C++ 类型是哪个消息 | 16 条消息（15 个头文件）的 `.proto`、全部 `.pb.h / .pb.cc`（protoc）、15 对转换（`.pb_conv.h` / `.pb_conv.cpp`）、登记它们的函数 |
| flatbuffers | `flatbuffers/fbs/`：10 个基础类型的 `.fbs`；`flatbuffers/include/.../builtin.hpp`、`flatbuffers/src/`：它们的转换；`flatbuffers/cmake/builtin_types.json` | 16 条消息（15 个头文件）的 `.fbs`、全部 `.fbs.h`（flatc）、15 对转换（`.fb_conv.h` / `.fb_conv.cpp`）、模式指纹、登记它们的函数 |

没有哪条消息的转换是手写的：手写的只有消息由之构成的基础类型。生成用的是 lux-cxx 的构建期接口（`lux_add_codegen_job` 等），
依赖关系完整：结构体、模板或类型表变了才重新生成。flatbuffers 的指纹步骤把它读过的每个文件（包括被包含的、已安装库的内置 `.fbs`）
写进 depfile，其中任何一个变了都会重新计算。

---

## 各种编码的开销

`test/serialization_bench`；2026-11-29，Linux：Manjaro、GCC 16、12 核，RelWithDebInfo；protobuf 35、flatbuffers 25.9.23。内置消息的三种写法：结构体自带的字节、flatbuffers、protobuf。（数据是在格式代码搬进 `codec/` 之前测的；转换代码和编解码函数没有变。搬迁之后在同一台机器上重跑了"编解码本身"一项作核对，结果在运行间的波动之内：`ImuStamped` 写 / 读 flatbuffers 129 / 70 ns、protobuf 140 / 292 ns；1920×1080×3 图像 flatbuffers 653 / 231 µs、protobuf 651 / 717 µs。内存和两进程之间的两张表没有重测。）

编解码本身（单进程；耗时取各批里最快的一批。"读"是读进一个新建的对象，与订阅者的做法相同）

| 消息 | 编码 | 线上字节 | 写 | 读 |
|------|------|---------:|---:|---:|
| `PoseStamped` | 自带 / flatbuffers / protobuf | 80 / 128 / 84 | 3 / 96 / 72 ns | 15 / 33 / 127 ns |
| `ImuStamped` | 自带 / flatbuffers / protobuf | 320 / 376 / 363 | 7 / 122 / 152 ns | 23 / 69 / 296 ns |
| `NavsatStamped` | 自带 / flatbuffers / protobuf | 120 / 184 / 131 | 3 / 115 / 71 ns | 17 / 54 / 137 ns |
| 图像 640×480×3 | 自带 / flatbuffers / protobuf | 921 640 / 921 696 / 921 633 | 26 / 50 / 51 µs | 25 / 26 / 69 µs |
| 图像 1920×1080×3 | 自带 / flatbuffers / protobuf | 6 220 840 / 6 220 896 / 6 220 835 | 259 / 645 / 620 µs | 230 / 232 / 705 µs |
| 图像组 2×1280×720×3 | 自带 / flatbuffers / protobuf | 5 529 672 / 5 529 728 / 5 529 655 | 221 / 558 / 557 µs | 196 / 200 / 611 µs |

- **线上大小**：图像三者只差几十字节（像素不压缩）。小消息 flatbuffers 最大（虚表和对齐，比 protobuf 多 4%–50%），自带的字节最小或与 protobuf 相当。
- **写**：两种格式都是自带字节的约两倍——像素被拷贝两次（进格式自己的缓冲，再进传输层的缓冲），自带字节一次。二者之间相差不到 5%。
- **读**：flatbuffers 与自带字节相同（校验后一次拷贝）；protobuf 是它们的约 3 倍（先解析进 protobuf 对象，再转成结构体）。小消息上 flatbuffers 比 protobuf 快 2.5–4 倍。
- **稳定后的堆分配**：三种写法写一条消息都是 0 次；读一条都只有新建消息对象的那一次（图像另有一块像素缓冲）。各自的工作缓冲在线程里复用。
- 同一张表在 Windows（MSVC 2022，RelWithDebInfo）上：图像的结论相同（1080p 读进已有对象：自带 166 µs、flatbuffers 182 µs、protobuf 824 µs）；**小消息相反，protobuf 的读（77–173 ns）比 flatbuffers（144–317 ns）快**，写互有胜负。

线程里保留的内存（1920×1080×3，每帧 5.93 MiB；在收发都需要的那几帧之外多出来的）

| | 发送线程 | 接收线程 |
|---|---|---|
| 自带的字节 | 0 | 0 |
| flatbuffers | +1 帧（构建缓冲） | 0 |
| protobuf | +1 帧（protobuf 对象） | +1 帧（protobuf 对象） |

两个进程之间，1920×1080×3 的图像流（发布端 / 订阅端各一个进程；延迟为 `publish()` 到回调）

| 路径 | 编码 | 30 帧/秒时的延迟 p50 / p99 | 订阅端每帧 CPU | 全速（Reliable） |
|------|------|---:|---:|---:|
| 共享内存 | 自带 | 4.8 / 6.2 ms | 2.3 ms | 745 帧/秒（4.3 GiB/s） |
| 共享内存 | flatbuffers | 6.3 / 6.4 ms | 2.3 ms | 544 帧/秒（3.2 GiB/s） |
| 共享内存 | protobuf | 8.1 / 8.4 ms | 4.1 ms | 457 帧/秒（2.6 GiB/s） |
| 网络（两个容器之间，TCP） | 自带 | 10.4 / 10.7 ms | 7.8 ms | 408 帧/秒（2.4 GiB/s） |
| 网络 | flatbuffers | 11.7 / 12.2 ms | 8.0 ms | 344 帧/秒（2.0 GiB/s） |
| 网络 | protobuf | 13.8 / 14.9 ms | 9.5 ms | 301 帧/秒（1.7 GiB/s） |

640×480×3、100 帧/秒经网络：延迟 p50 为 1.47 / 1.67 / 1.83 ms（自带 / flatbuffers / protobuf）。各项都没有丢帧；每项只跑了一遍 6 秒，只宜看相对关系。"网络"是同一台主机上两个网络隔离的容器，经过完整的 TCP 协议栈但没有物理链路；真实链路上带宽先成为限制（见 [node/DESIGN.md](../node/DESIGN.md) 的 Wi-Fi 数据），编码之间的差别会被它盖住。30 帧/秒时的延迟高于全速时的每帧时间，是因为低频下每帧都落在冷的内存和降频的核上。

---

## 测试

| 测试 | 内容 | 用例数 |
|------|------|--------|
| `codec_test`（`test/`） | 编码标识的打包、格式的注册（名字、顺序、重复注册）、`choose()` 的各种情形、消息的编码表 | 56 项 |
| `conversion_test`（`protobuf/test/`） | 每条内置消息经 protobuf 往返，每个字段都被写出；自相矛盾的消息转成空值；`std::array` 字段（少于、多于 N 个；一对图像的字节就是两张图的图像组）；注册之后每条消息都有编码；protobuf 类直接作消息 | 111 项 |
| `fb_conversion_test`（`flatbuffers/test/`） | 每条内置消息经 flatbuffers 往返；截断和逐字节损坏的缓冲；自相矛盾的消息；注册之后每条消息都有编码、各模式的指纹互不相同、从奇数地址读取 | 120 项 |
| `user_message_test`（`test/user_msgs/`） | 自己的消息：生成的名字和自带编码；用两种格式各自生成、注册、往返（含一个 `Eigen::Matrix4d` 字段，16 个值都要回来；消息结构体的 `std::array`；定长 Eigen 类型的 `std::vector` 和 `std::array`）；与内置消息一起注册；格式的顺序 | 24 项（两种格式都开时） |
| `message_transport_test`（`test/`） | 真实的内置消息（定长的 IMU 流 + 带像素的图像流）经 `node` 在两个进程间传递，7 组场景：同机不注册、同机指定格式、跨机每种格式、发布者两种而订阅者一种、没有共同格式、跨机不注册、protobuf 类的发布者对结构体的订阅者。按构建里有的格式裁剪 | 端到端 |
| `serialization_bench`（`test/`） | 不是测试：打印各种编码的大小、耗时、内存和端到端延迟 | — |

`node` 自己的测试（`node/test/encoding_test`）用测试里注册的玩具格式验证协商逻辑，不依赖任何真实格式。

```
codec/
├── include/、src/      接口和注册表                              → 组件 codec
├── protobuf/           protobuf    （按选项构建）                → 组件 codec_protobuf
├── flatbuffers/        flatbuffers （按选项构建）                → 组件 codec_flatbuffers
└── test/
```
