# lux-communication

C++20 的发布 / 订阅通信库：同一进程内、同一台机器的进程之间（共享内存）、不同机器之间（UDP / TCP），用同一套接口，
库按对端在哪里自己选通路。同名接口的语义与 ROS 2（rclcpp）一致。

```cpp
#include <lux/communication/Node.hpp>
namespace comm = lux::communication;

comm::Node node("talker");
auto pub = node.createPublisher<int>("chatter");
auto sub = node.createSubscriber<int>("chatter", [](const int& v) { /* ... */ });
pub->publish(42);
comm::spin(node);
```

## 组件

一个包（`find_package(lux-communication REQUIRED COMPONENTS ...)`），六个组件，目标名 `lux::communication::<组件>`：

| 组件 | 内容 | 依赖 | 文档 |
|------|------|------|------|
| `node` | 节点、发布者、订阅者、执行器；发现、共享内存、网络 | `codec`、`message`、lux-cxx、concurrentqueue | [node/README.md](node/README.md)（用法）、[node/DESIGN.md](node/DESIGN.md)（实现） |
| `message` | 把结构体变成消息：标注、结构体自带的编码、生成其描述的 CMake 函数。只有头文件 | 无 | [message/README.md](message/README.md) |
| `builtin_msgs` | 内置消息结构体（时间戳、位姿、IMU、图像……）。不带任何序列化库 | `message`、Eigen、图像库 | [builtin_msgs/README.md](builtin_msgs/README.md) |
| `codec` | 消息怎样变成给别的进程的字节：接口和运行时注册表 | lux-cxx（头文件） | [codec/README.md](codec/README.md) |
| `codec_protobuf` | 一种线上格式：protobuf（选项 `LUX_COMMUNICATION_CODEC_PROTOBUF`，默认 ON） | `codec`、`builtin_msgs`、protobuf | 同上 |
| `codec_flatbuffers` | 一种线上格式：flatbuffers（选项 `LUX_COMMUNICATION_CODEC_FLATBUFFERS`，默认 OFF） | `codec`、`builtin_msgs`、flatbuffers | 同上 |

要链接哪些：

- 只收发自己的类型（平凡可拷贝的结构体，或自己写字节的类型），进程内或本机：只要 `node`。
- 自己定义带字段描述的消息：加 `message`；用内置消息：加 `builtin_msgs`。
- 跨机器、且两端构建可能不一致：再链接一种线上格式，并在创建端点之前注册一次（`codec::registerProtobuf()` / `codec::registerFlatbuffers()`）。
  `node` 不链接任何格式，源码里也没有它们的名字。

## 构建

依赖 lux-cmake-toolset 和 lux-cxx（构建时需要它的反射生成器：`-DENABLE_REFLECTION=ON` 构建的 lux-cxx）。
消息的描述、`.proto` / `.fbs`、结构体与它们之间的转换都在构建时从结构体生成，源码树里没有生成的文件。

```
cmake -S . -B build -DCMAKE_PREFIX_PATH=<lux-cmake-toolset、lux-cxx 等的安装目录>
cmake --build build
cmake --install build --prefix <安装目录>
```

| CMake 选项 | 默认 | 含义 |
|------------|------|------|
| `LUX_COMMUNICATION_CODEC_PROTOBUF` | ON | 构建 `codec_protobuf`（需要 protobuf 和 protoc） |
| `LUX_COMMUNICATION_CODEC_FLATBUFFERS` | OFF | 构建 `codec_flatbuffers`（需要 flatbuffers 和 flatc） |
| `ENABLE_NODE_TEST` / `ENABLE_MESSAGE_TEST` / `ENABLE_BUILTIN_MSGS_TEST` / `ENABLE_CODEC_TEST` | ON | 各组件的测试程序（与 lux-cxx、lux-dataset 的 `ENABLE_*_TEST` 同一套命名） |
| `LUX_CXX_CODEGEN_DIR`、`LUX_META_GENERATOR_EXECUTABLE` | 空 | 交叉编译时指向构建机上的反射生成器，见 [message/README.md](message/README.md#交叉编译) |

平台：Windows（MSVC 2022）、Linux（GCC / Clang）、Android（NDK；没有进程间共享内存，同一设备的进程之间经网络）。macOS / BSD 不支持。

## 目录

```
message/        组件 message
builtin_msgs/   组件 builtin_msgs
codec/          组件 codec；codec/protobuf、codec/flatbuffers 是两种格式的实现
node/           组件 node（include/ 是公开头文件，pinclude/ 不安装）
```
