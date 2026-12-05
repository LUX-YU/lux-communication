# lux-communication / message

把一个 C++ 结构体变成消息：结构体上的标注、构建时从结构体生成描述的 CMake 函数、以及结构体自带的编码。
只有头文件和 CMake 脚本，不链接任何库，没有依赖（字段里有 Eigen 类型时用到 Eigen）。

做成消息的结构体：

- 有一个在所有构建、编译器、平台上都相同的**名字**（包名 + 消息名），两端靠它认出是同一种消息；
- 有**自带的编码**：可以经 `node` 在同一台机器的进程间传递，两端构建一致时也可以跨机器，不需要任何序列化库；
- 可以再用 `codec_protobuf` / `codec_flatbuffers` 的 CMake 函数生成 `.proto` / `.fbs` 和转换（见 [codec/README.md](../codec/README.md)）。

内置消息（[builtin_msgs](../builtin_msgs/README.md)）就是这样做出来的，它只是这个组件的一个使用者。

---

## 用法

```cmake
find_package(lux-communication REQUIRED COMPONENTS message)
include_component_cmake_scripts(lux::communication::message)

add_library(my_msgs INTERFACE)                       # 只有头文件也可以
target_include_directories(my_msgs INTERFACE include)
target_link_libraries(my_msgs INTERFACE lux::communication::message)   # 字段里有内置消息时再加 builtin_msgs

lux_target_add_message_meta(
    TARGET        my_msgs
    INCLUDE_ROOT  ${CMAKE_CURRENT_SOURCE_DIR}/include
    HEADERS       ${CMAKE_CURRENT_SOURCE_DIR}/include/my/msgs/reading.st.h
)
```

```cpp
// include/my/msgs/reading.st.h
#pragma once
#include <cstdint>
#include <string>

#include <lux/communication/message/msg_meta.hpp>

namespace my::msgs                               // 必须与目录 my/msgs 对应
{
    struct LUX_MSG_STRUCT(Reading) ReadingS      // 消息叫 my.msgs.Reading
    {
        LUX_MSG_FIELD(1) uint64_t    stamp = 0;  // 字段号：线上的含义，写了就不能再改
        LUX_MSG_FIELD(2) std::string sensor;
        LUX_MSG_FIELD(3) double      value = 0;
        LUX_MSG_SKIP     int         cache = 0;  // 不是消息的一部分
    };
}

#ifndef __LUX_PARSE_TIME__
#include "my/msgs/reading.meta.h"                // 构建时生成：名字、字段、自带的编码
#endif
```

之后 `ReadingS` 就可以发布、订阅了，同一台机器的其它进程照样收得到。

`lux_target_add_message_meta()` 的参数：

| 参数 | 含义 |
|------|------|
| `TARGET` | 这些头文件属于的目标（可以是 INTERFACE 库） |
| `INCLUDE_ROOT` | 头文件相对于它被包含的目录 |
| `HEADERS` | 带 `LUX_MSG_STRUCT` 的头文件 |
| `OUTPUT_DIR`（可选） | 生成到哪里；默认 `<构建目录>/lux_messages/<TARGET>/meta` |

每个头文件生成一个 `<name>.meta.h`，放在 `OUTPUT_DIR/include` 下，这个目录已加进目标的接口包含路径；安装时连同头文件一起安装。
源码树里没有生成的文件：改了结构体，重新构建即可。不认识的参数是错误。

---

## 定义消息

### 标注（`message/msg_meta.hpp`）

| 标注 | 含义 |
|------|------|
| `struct LUX_MSG_STRUCT(Name) XxxS` | 这个结构体是消息 `Name`（结构体名习惯上以 `S` 结尾，与消息名区分） |
| `LUX_MSG_FIELD(n)` | 字段号 `n`（从 1 起） |
| `LUX_MSG_SKIP` | 不属于消息的成员 |
| `enum class LUX_MSG_ENUM(Name[, Message]) E` | 枚举 `Name`；第二个参数表示它嵌在哪个消息里 |

标注在正常编译时展开为空：不引入任何头文件，不占任何空间。

### 规则

违反时构建（配置或生成那一步）失败，并用结构体的话说明哪里不对。标 ★ 的几条只有线上格式的生成函数
（`lux_target_add_protobuf_messages` / `lux_target_add_flatbuffers_messages`）检查，见[注意事项](#注意事项)。

- **命名空间就是目录** ★：头文件在 `INCLUDE_ROOT` 下的目录就是结构体的命名空间，也是消息的包名：
  `my/msgs/` → `my::msgs` → `my.msgs.Reading`。头文件不能直接放在 `INCLUDE_ROOT` 里。
- **每个成员都要标注** ★：`LUX_MSG_FIELD(n)` 或 `LUX_MSG_SKIP`。
- **字段号写出来，不是数出来**，按从小到大的顺序声明；一个字段的号一旦用了就不能改——增删、重排字段时其它字段的号不变。
- **字段名用小写** ★（protobuf 生成的访问函数是小写的）。
- **枚举**的第一个值是 0，取值升序 ★（proto3 和 flatbuffers 的要求）。
- **字段的类型**是下表里的 ★。
- 头文件的末尾必须是上面那三行 `#ifndef __LUX_PARSE_TIME__ / #include "<name>.meta.h" / #endif`：否则有的源文件看得到消息的描述、有的看不到。

### 字段可以是什么

| 类型 | 说明 |
|------|------|
| 数：`bool`、`int8_t`…`int64_t`、`uint8_t`…`uint64_t`、`float`、`double` | `char`、`long double` 等在线上格式里没有对应类型的不行 |
| `std::string` | |
| 枚举（带 `LUX_MSG_ENUM`） | |
| 其它消息结构体 | 同一组的，或别的组的（内置消息也可以） |
| Eigen 的向量、矩阵、四元数 | `Eigen::Vector3d`、`Eigen::Matrix3d`、`Eigen::Quaterniond`、`Eigen::VectorXd`、`Eigen::MatrixXd` 等。自带的编码都支持；线上格式只认它们基础类型表里列出的 |
| 自己写字节的类型 | 提供了 `lux_serialize` 等三个函数的类型（如内置的 `ImageS`），见[一个类型怎样说明自己](#一个类型怎样说明自己hookshpp) |
| `std::vector<T>` / `std::array<T, N>` | `T` 是消息结构体、Eigen 类型或自己写字节的类型。数、字符串、枚举的 vector / array **不行** |

线上格式另有它们自己的类型表：一种类型能用于结构体自带的编码，不等于每种格式都有它。见 [codec/README.md](../codec/README.md)。

---

## 结构体自带的编码

生成的 `.meta.h` 给结构体一种编码（`message/native.hpp`），哪种写法由成员类型在编译时决定：

- **按内存原样拷贝**：成员全是数、枚举、定长数组、定长 Eigen 类型时。一次 `memcpy`；`LUX_MSG_SKIP` 的成员也一并带过去。
- **逐字段写**：带动态数据（`std::string`、`std::vector`、动态大小的 Eigen、自己写字节的类型）时。定长的部分按字节写，动态的部分前面带长度。

两种写法都带**布局指纹**：字段的名字和类型，按原样拷贝的还有大小、对齐、每个字段的偏移和字节序。指纹放在编码标识里，
两个进程的指纹不同时这种编码不会被选中——结构体改了的两个构建不会把字节读错，只是不连接（或改用两端共有的线上格式）。

读入时不信任字节里的任何长度：先和剩余字节数比较，再分配。

---

## 一个类型怎样说明自己（`hooks.hpp`）

携带消息的库按参数相关查找（ADL）在类型旁边找这几个函数：

| 函数 | 含义 |
|------|------|
| `uint64_t lux_native_fingerprint(const T*)` | "我的字节就是消息"：按内存原样拷贝，指纹相同才交换。指纹要随一切改变字节含义的东西而变 |
| `size_t lux_serialized_size(const T&)`<br>`size_t lux_serialize(const T&, void* buf, size_t max)`<br>`bool lux_deserialize(T&, const void* buf, size_t len)` | "我自己写"：类型自己的编码。`lux_serialize` 返回写入的字节数，失败返回 0；`lux_deserialize` 字节不是一条消息时返回 `false` |
| `uint64_t lux_serialize_fingerprint(const T*)`（可选） | 两个构建写出的字节可能互不相认时用来区分 |
| `constexpr bool lux_deserialize_reuses(const T*)`（可选，返回 `true`） | `lux_deserialize` 会完整覆盖一个装过别的消息的对象（并保留能保留的缓冲）：接收方可以把下一条消息读进用过的对象。内置 `ImageS` 声明了它 |
| `std::string_view lux_message_name(const T*)` | 消息的名字（`node` 的 `TypeIdentity.hpp` 用） |

标注过的结构体由生成的 `.meta.h` 得到其中一组；不是消息结构体的类型（内置的 `ImageS`）可以手写，结构体自带的编码会用它们。
别的库的类型作为成员：特化 `message::native::Leaf<T>`，例子是 `native_eigen.hpp`。特化里用到的
`native::Writer`（写入）、`native::Reader`（读外来的字节，不可信）、`native::Hasher`（布局指纹）都在 `native.hpp` 里公开。

**读进用过的对象（`native::ReadsIntoUsed<T>`）。** 编译期判断：`native::read()` 是否会像对新对象一样完整设置一个装过别的消息的对象。
数字、枚举、`std::string`、由这些组成的 `std::vector` / `std::array` 和描述过的结构体都是；`Leaf<T>` 要自己声明
`static constexpr bool reads_into_used = true;`（Eigen 的已声明），自己写字节的类型要声明 `lux_deserialize_reuses`。
满足时，`node` 把来自其它进程的大消息读进订阅者留下的旧对象，`std::vector` 的元素也原地读入（图像保留像素缓冲）；
不满足时一律读进新对象，与以前相同。

---

## 交叉编译

生成器在构建机上运行，而为目标平台找到的 lux-cxx 通常不带反射。用两个变量指向构建机上的那一份：

```
-DLUX_CXX_CODEGEN_DIR=<构建机的 lux-cxx>/share/lux-cxx/reflection_generator/cmake_scripts
-DLUX_META_GENERATOR_EXECUTABLE=<构建机的 lux-cxx>/bin/lux_meta_generator[.exe]
```

头文件按**目标平台**解析（带上目标编译器的 `--target`、`--sysroot` 和内置头文件目录），所以 `long` 的宽度之类与目标一致。
生成器用的 libclang 要读得懂目标平台的标准库头文件：NDK r30 的 libc++ 要求 clang 19 以上。libclang 的 C 接口跨版本兼容，
把生成器连同 NDK 自带的 `libclang.dll` 放在同一个目录里就能用。

---

## 注意事项

- **构建时**需要 lux-cxx 的反射生成器（lux-cxx 以 `-DENABLE_REFLECTION=ON` 构建；它的 deb 包是这样构建的）；构建出来的东西不需要它。
- **字段号是线上的含义**：已经发布过的消息，不要改已有字段的号，删掉的字段的号也不要再给别的字段用。
- **只用 `lux_target_add_message_meta()`、不用任何线上格式时，标 ★ 的规则不检查**：没有标注的成员被当作字段计入自带的编码和指纹，
  不会报"没有编号"；命名空间、字段名的大小写、枚举的取值、字段的类型也不查。加上某种格式的生成函数后才会查出来——
  所以新定义的消息最好从一开始就过一遍格式的生成。
- **头文件按文本扫描**找 `LUX_MSG_STRUCT`：注释里、或被注释掉的 `LUX_MSG_STRUCT` / `LUX_MSG_FIELD` 会被当真；`struct` 和结构体名之间有别的记号
  （导出宏、`alignas`）时，这个结构体会被漏掉。标注照上面的样子写。
- **指纹不能因为库自己的改动而变**：`message_test`、`native_test`（内置消息）和 `unified_transport_test`（平铺的结构体）钉死了一组数值。
  结构体改了，指纹当然会变；那是故意的。
- 字段里有内置消息（比如 `TimestampS`）时，链接 `builtin_msgs`。

---

## 目录

```
message/
├── include/lux/communication/message/
│   ├── msg_meta.hpp            # 标注
│   ├── hooks.hpp               # 一个类型怎样说明自己；对应的 concept
│   ├── native.hpp              # 结构体自带的编码、布局指纹
│   └── native_eigen.hpp        # Eigen 成员（生成的 .meta.h 需要时才包含）
├── cmake/
│   ├── lux_message_codegen.cmake   # lux_target_add_message_meta()，以及各线上格式共用的步骤
│   ├── message.meta.h.inja         # <name>.meta.h 的模板
│   ├── message.validation.json.inja # 生成之前的检查
│   └── scalar_types.json           # 标量类型表
└── test/
    ├── include/plain_msgs/sample.st.h   # 只需要本组件的消息：没有 Eigen，没有内置消息
    └── message_test.cpp                 # 只链接 lux::communication::message：名字、分类、指纹、往返、损坏的字节
```
