# lux-communication / builtin_msgs

常用的几何、传感器消息，以 C++ 结构体的形式给出（`*.st.h`）。只有结构体和图像需要的东西：依赖 Eigen 和组件 `message`，
读图像文件用 stb（找得到时还有 libjpeg-turbo）；不依赖任何序列化库，编译出来的库也不依赖 lux-cxx。
只需要这些类型的程序（例如读写数据集的工具）链接它就够了。

```cmake
find_package(lux-communication REQUIRED COMPONENTS builtin_msgs)
target_link_libraries(app PRIVATE lux::communication::builtin_msgs)
```

```cpp
#include <lux/communication/Node.hpp>
#include <lux/communication/builtin_msgs/sensor_msgs/imu_stamped.st.h>

namespace comm = lux::communication;
using comm::builtin_msgs::sensor_msgs::ImuStampedS;

auto pub = node.createPublisher<ImuStampedS>("imu");
ImuStampedS msg;
comm::builtin_msgs::common_msgs::timestamp_from_ns(msg.timestamp, now_ns);
msg.imu.angular_velocity = Eigen::Vector3d(0.0, 0.0, 0.1);
pub->publish(msg);
```

结构体怎样变成 protobuf、flatbuffers，不在这里：那是各个格式库的事（[codec/README.md](../codec/README.md)），需要的程序再去链接。

---

## 消息

命名空间 `lux::communication::builtin_msgs::<包>`，头文件 `lux/communication/builtin_msgs/<包>/<名字>.st.h`，
消息的名字是 `lux.communication.builtin_msgs.<包>.<消息>`（各种格式里也是这个名字）。

| 包 | 结构体 | 消息 | 字段 |
|----|--------|------|------|
| `common_msgs` | `TimestampS` | `Timestamp` | `secs`、`nsecs` |
| `geometry_msgs` | `PoseS` | `Pose` | `position`（`PointS`）、`orientation`（`QuaternionS`） |
| | `PoseStampedS` | `PoseStamped` | `timestamp`、`pose` |
| | `TransformS` | `Transform` | `translation`、`rotation` |
| | `TransformStampedS` | `TransformStamped` | `timestamp`、`transform` |
| | `TwistS` / `AccelS` | `Twist` / `Accel` | `linear`、`angular` |
| `sensor_msgs` | `ImuS` | `Imu` | `orientation`、`angular_velocity`、`linear_acceleration` 及三者的协方差（`Matrix3S`） |
| | `ImuStampedS` | `ImuStamped` | `timestamp`、`imu` |
| | `ImuParametersS` | `ImuParameters` | `extrinsics`、`rate_hz`、陀螺仪和加速度计的噪声密度、随机游走 |
| | `CameraParametersS` | `CameraParameters` | `intrinsics`（`Matrix3S`）、`extrinsics`、`distortion`（`Vector5S`） |
| | `NavsatS` | `Navsat` | `latitude`、`longitude`、`altitude`、`position_covariance`、`status`、`service`（枚举） |
| | `NavsatStampedS` | `NavsatStamped` | `timestamp`、`navsat` |
| | `ImageS` | `Image` | 不是结构体，见下 |
| | `ImageStampedS` | `ImageStamped` | `timestamp`、`image` |
| | `ImageGroupStampedS` | `ImageGroupStamped` | `timestamp`、`images`（`std::vector<ImageS>`，任意张） |
| | `ImagePairStampedS` | `ImagePairStamped` | `timestamp`、`images`（`std::array<ImageS, 2>`，双目） |

基础类型是 Eigen 的别名：`Vector2S`…`Vector5S`、`VectorNS`（`VectorXd`）、`Matrix3S`、`Matrix4S`、`MatrixNS`（`MatrixXd`）、
`PointS`（`Vector3d`）、`QuaternionS`（`Quaterniond`）。

### 时间戳

```cpp
namespace cm = lux::communication::builtin_msgs::common_msgs;
cm::TimestampS t;
cm::timestamp_from_ns(t, ns);          // 纳秒 → secs / nsecs
uint64_t ns2 = cm::timestamp_to_ns(t); // secs / nsecs → 纳秒
```

`TimestampS` 带着 `lux_message_time()`：成员 `TimestampS timestamp` 的结构体（内置的 `*StampedS`，或你自己的）就是
`TimedMessage`，`TimeOrderedExecutor` 按它排序，不用另外写任何东西。时间的时钟要和执行器的一致（默认系统时钟）。

### 图像（`ImageS`）

`ImageS` 是一个类，不是由字段描述的结构体：它自己写自己的字节（`lux_serialize` 等），名字是 `lux.communication.builtin_msgs.sensor_msgs.Image`。

```cpp
using lux::communication::builtin_msgs::sensor_msgs::ImageS;

ImageS a("frame.png");                 // 读文件（8 位）；失败时 isLoaded() 为 false
a.loadNative("depth.png");             // 16 位的 PNG 保持 16 位（elementSize() == 2）

ImageS b(640, 480, 3);                 // 分配、不初始化：直接往 data() 里写
ImageS c(640, 480, 3, pixels);         // 拷贝一份像素
ImageS d(640, 480, 1, 2, depth);       // 每个通道 2 字节

b.width(); b.height(); b.channels(); b.elementSize(); b.data(); b.sizeBytes();
b.allocate(w, h, ch, elem);            // 变成这个形状，像素待写；形状相同时复用缓冲
```

像素按行紧排，没有行间填充，通道交错存放。

---

## 消息在各条路径上怎么走

| 路径 | 没有注册任何格式 | 注册了格式 |
|------|-----------------|-----------|
| 同一进程 | 传对象本身，不编码 | 同左 |
| 同一台机器的另一个进程 | 结构体自带的编码 | 同左（除非端点用 `encodings` 指定了格式） |
| 另一台机器 | 两端构建一致（布局指纹相同）时用结构体自带的编码；否则不连接 | 两端共同的格式，按发布者注册的顺序 |

结构体自带的编码（组件 `message` 的 `native.hpp`，见 [message/README.md](../message/README.md)）：

- **按内存原样拷贝**：成员全是数、枚举、定长 Eigen 类型的结构体（位姿、变换、IMU、导航定位、相机和 IMU 参数等）。一次 `memcpy`。
- **逐字段写**：带图像的结构体。定长的部分按字节写，图像是"形状 + 像素"，每一侧拷贝一次像素。

读入时不信任字节里的任何长度：先和剩余字节数比较再分配；形状和像素数对不上的图像被拒绝。

---

## 注意事项

- **改结构体会改变指纹**：两个构建的内置消息不一样（比如一端是旧版本的库）时，它们不按字节互传，只能经两端共有的线上格式连接。
  跨机器、两端版本可能不一致时注册 protobuf（按字段号读，增减字段仍能互通）。
- **`ImagePairStampedS` 与 `ImageGroupStampedS` 是两种消息**：一对图像的发布者不会连到图像组的订阅者。
- **一条 `ImageStampedS` 的大小就是像素的大小**：1920×1080×3 约 6 MB。经共享内存时它放不进默认 1 MiB 的 ring 槽位，走发布者的数据池
  （默认 64 MiB，约十帧）；连续发大图时按需要调大 `PublisherOptions::shm.pool_size`，或把 `shm.ring_slot_size` 调到一帧放得下。
- `ImageS` 的拷贝构造会拷贝全部像素。在进程内传图像时，发布 `std::shared_ptr<ImageStampedS>`、回调以 `std::shared_ptr` 接收，可以一次拷贝也不做。
- 读图像文件的函数（`load`、`loadNative`、按路径的构造函数）是同步的，在调用线程上解码。

---

## 一条消息只在一个地方描述：它的结构体

```cpp
// include/lux/communication/builtin_msgs/sensor_msgs/imu_stamped.st.h
namespace lux::communication::builtin_msgs::sensor_msgs
{
    struct LUX_MSG_STRUCT(ImuStamped) ImuStampedS      // 消息叫 ImuStamped
    {
        LUX_MSG_FIELD(6) common_msgs::TimestampS timestamp;   // 字段号 6
        LUX_MSG_FIELD(7) ImuS                    imu;
    };
}

#ifndef __LUX_PARSE_TIME__
#include "lux/communication/builtin_msgs/sensor_msgs/imu_stamped.meta.h"
#endif
```

库构建时由 `lux_target_add_message_meta()` 为每个头文件生成 `<name>.meta.h`（名字、字段、自带的编码），放在构建目录里，
随头文件一起安装；`codec_protobuf` / `codec_flatbuffers` 再由同样的头文件生成 `.proto` / `.fbs` 和转换。源码树里没有生成的文件。
规则和自己定义消息的做法见 [message/README.md](../message/README.md)。

---

## 目录

```
builtin_msgs/
├── include/lux/communication/builtin_msgs/
│   ├── common_msgs/            # 时间戳；Eigen 向量 / 矩阵的别名
│   ├── geometry_msgs/          # 位姿、变换、速度、加速度
│   └── sensor_msgs/            # 图像、IMU、相机参数、导航定位
├── src/                        # ImageS 的实现
└── test/
    ├── native_test.cpp         # 结构体自带的编码：分类、名字、指纹、往返、损坏的字节；指纹的数值本身（129 项）
    └── samples.hpp             # 每条消息的样本，各格式的测试共用
```
