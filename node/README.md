# lux-communication / node

节点、发布者、订阅者、执行器。同一套接口覆盖三种距离，库按对端在哪里自己选通路：

| 对端在哪里 | 通路 | 消息怎么过去 |
|-----------|------|-------------|
| 同一进程 | 进程内 | 对象本身（小消息按值，其余共用一个 `shared_ptr`），不编码 |
| 同一台机器的其它进程 | 共享内存 | 每个接收节点一条 ring，大消息经发布者的数据池 |
| 其它机器 | UDP / TCP | 小消息走 UDP，大消息和 Reliable 发布者的全部消息走 TCP |

同名接口的语义与 ROS 2（rclcpp）一致；rclcpp 抛异常的地方，这里什么也不做、直接返回（`addNode()` 返回 `false`）。
库内部怎么实现、各种格式和限制的来由见 [DESIGN.md](DESIGN.md)。

---

## 目录

- [构建与链接](#构建与链接)
- [最小示例](#最小示例)
- [基本概念](#基本概念)
- [发布](#发布)
- [订阅](#订阅)
- [执行器](#执行器)
- [选项](#选项)
- [跨进程、跨机器](#跨进程跨机器)
- [停止与销毁](#停止与销毁)
- [诊断](#诊断)
- [注意事项](#注意事项)
- [完整示例：多传感器融合](#完整示例多传感器融合)
- [速查](#速查)
- [测试](#测试)

---

## 构建与链接

```cmake
find_package(lux-communication REQUIRED COMPONENTS node)

add_executable(my_app main.cpp)
target_link_libraries(my_app PRIVATE lux::communication::node)
```

- 用内置消息（`ImuStampedS`、`ImageStampedS` 等）再加组件 `builtin_msgs`；自己定义带字段描述的消息加组件 `message`。
- 跨机器、且两端构建可能不一致时，链接一种线上格式（`codec_protobuf` / `codec_flatbuffers`）并在启动时注册一次，见
  [codec/README.md](../codec/README.md)。`node` 本身不链接任何格式。
- 依赖：lux-cxx（`concurrent`、`compile_time`、`algorithm`）、cameron314/concurrentqueue（出现在公开头文件里，使用者也需要它）；
  Windows 上 `ws2_32`。
- 构建选项 `ENABLE_NODE_TEST`（默认 ON）：测试程序。

头文件：

| 头文件 | 内容 |
|--------|------|
| `lux/communication/Node.hpp` | `Node`、`Domain`、`Publisher<T>`、`Subscriber<T>`、`CallbackGroup`、三种选项、QoS、诊断、`spin(node)`、`shutdown()` ——一般只要这一个 |
| `lux/communication/executor/SingleThreadedExecutor.hpp` 等四个 | 执行器，用哪个包含哪个 |
| `lux/communication/TypeIdentity.hpp` | `LUX_COMMUNICATION_MESSAGE_NAME`、`messageName<T>()` |
| `lux/communication/MessageTraits.hpp` | `TriviallyCopyableMessage`、`SmallValueMessage`、`TimedMessage`（`Node.hpp` 已带） |

`detail/` 下的头文件和名字空间 `lux::communication::detail` 不是接口：`Publisher<T>` / `Subscriber<T>` 这两个模板用到它们，
所以随头文件安装。

---

## 最小示例

```cpp
#include <chrono>
#include <iostream>
#include <thread>

#include <lux/communication/Node.hpp>
#include <lux/communication/executor/SingleThreadedExecutor.hpp>

int main() {
    namespace comm = lux::communication;

    // 1. 创建节点（使用默认 Domain）
    comm::Node node("my_node");

    // 2. 创建 Publisher 和 Subscriber
    auto pub = node.createPublisher<int>("/counter");
    auto sub = node.createSubscriber<int>("/counter",
        [](const int& value) {
            std::cout << "Received: " << value << "\n";
        });

    // 3. 创建 Executor 并驱动回调
    comm::SingleThreadedExecutor executor;
    executor.addNode(node);
    executor.start();              // 回调在执行器自己的线程上执行

    // 4. 发布消息
    for (int i = 0; i < 10; ++i)
        pub->publish(i);

    std::this_thread::sleep_for(std::chrono::milliseconds(100));
}   // 5. 没有要手工收尾的：执行器停止并回收线程，订阅者退订，发布者撤回公告，节点关闭
```

同一个程序拆成两个进程（一个发、一个收）不用改任何代码：默认的 `Reach::Machine` 就包括本机的其它进程。
到其它机器要把节点的 `reach` 设成 `Reach::Network`（见[选项](#选项)）。

---

## 基本概念

**Domain（域）**：通信空间，端点只在同一个域里互相找到。`Domain d(1);` 创建 1 号域；不指定时用 0 号域
（`Domain::defaultDomain()`，整个进程一个）。不同进程、不同机器上 ID 相同的域是同一个。域必须比在它里面创建的节点活得久。

**Node（节点）**：发布者和订阅者在节点上创建。节点决定它们最远到哪里（`NodeOptions::reach`），节点的订阅者由一个执行器驱动，
节点有一个按需启动的 IO 线程收其它进程来的消息。`Node(name, domain = Domain::defaultDomain(), options = {})`。

**话题**：一个名字加一种消息类型。名字和类型都相同的发布者与订阅者互相连接，不论它们在哪个节点、哪个进程、哪台机器
（只要都在范围内）。名字相同、类型不同的不连接，两端各报告一条 `TypeMismatch`。

**Reach（范围）**：每一级包含前一级。

| `Reach` | 能到达 | 怎么找到对方 | 打开 socket |
|---------|--------|-------------|------------|
| `Process` | 本进程 | 不需要 | 否 |
| `Machine`（节点的默认） | + 本机其它进程 | 共享内存里的注册表 | 否 |
| `Network` | + 其它机器 | 注册表 + 局域网组播 | 是（桌面系统的防火墙会询问） |

节点的 `reach` 是它所有端点的上限；`PublisherOptions::reach` / `SubscriberOptions::reach` 可以再收窄单个端点
（默认 `Network`，即不额外限制）。实际范围用 `node.reach()` 查：发现服务起不来时节点退到 `Process`，并报告诊断。

**句柄就是所有权**：`createPublisher()` / `createSubscriber()` 返回 `std::shared_ptr`，最后一份释放时端点停止并销毁。
不保存返回值等于立刻退订（编译器会因 `[[nodiscard]]` 警告）。

**消息类型**：任何可以拷贝构造的 C++ 类型都能在进程内发布。到其它进程，类型还要能变成字节——见[跨进程、跨机器](#跨进程跨机器)。

---

## 发布

```cpp
auto pub = node.createPublisher<MyMsg>("topic/name");           // 第二个参数可选：PublisherOptions

pub->publish(msg);                                // 拷贝一份给本进程的订阅者；给其它进程的按编码写出
pub->publish(std::make_shared<MyMsg>(...));       // 本进程的订阅者拿到这个指针，不拷贝；不能是空指针
pub->emplace(arg1, arg2);                         // 就地构造再发布
```

**借出一条消息就地填写**（`TriviallyCopyableMessage` 类型）：有其它进程的订阅者时消息直接建在共享内存的数据池里，
发布时发布端一次拷贝也不做；没有时建在堆上。

```cpp
auto loan = pub->loan();          // 总是给出一条消息
loan->x = 42;
pub->publish(std::move(loan));    // 之后 loan 为空；不发布就让它离开作用域，存储自动还回去
```

**有多少订阅者**：

```cpp
pub->intraProcessSubscriberCount();   // 本进程的：创建即在
pub->interProcessSubscriberCount();   // 其它进程的（本机或其它机器）：已经被发现、并且有通路的
pub->subscriberCount();               // 两者之和
```

这些是给人看的（没人订阅时省掉一条昂贵消息的准备、排查"为什么那边收不到"），不是用来决定什么时候发布的：发布者不等订阅者，
库也没有"等订阅者出现"的接口。

- `publish()` 可以从任意多个线程同时调用。
- 发布者不为后来的订阅者保留任何消息：订阅者被发现之前（同机几毫秒，跨机器可到一两秒）发布的，它收不到。
- BestEffort（默认）发布者不等跟不上的订阅者：其它进程的订阅者 ring 满了、连接堵了，这一条它就收不到（它自己数得到少了几条）。
  要等就用 `Reliability::Reliable`，见 [QoS](#qos)。
- 本进程的订阅者总是拿到每一条，留多少由它自己的 QoS 决定。

---

## 订阅

```cpp
// 回调写成引用：只在回调里用这条消息
auto sub = node.createSubscriber<MyMsg>("topic/name",
    [](const MyMsg& msg) { /* ... */ });

// 回调写成指针：要把消息留到回调之后（放进队列、交给别的线程），又不想拷贝
auto sub2 = node.createSubscriber<MyMsg>("topic/name",
    [](std::shared_ptr<MyMsg> msg) { /* 保存 msg */ });
```

完整的形式（中括号里的可以省略）：

```cpp
node.createSubscriber<T>(topic, callback, [options], [filter]);
node.createSubscriber<T>(topic, callback, group, [options], [filter]);
```

- **回调**的参数是 `const T&` 或 `std::shared_ptr<T>`（`std::shared_ptr<const T>` 也行），按你写的来；两种都能接受的
  （`[](const auto& m)`）拿到引用。库内部怎么存放（小的平凡类型按值、其余 `shared_ptr`）与此无关，形式不一致时库转换：
  给引用总是免费的，给按值存放的小消息一个指针要多一次分配。
- 以指针拿到的消息**可能和别的订阅者共用同一个对象**（同进程的几个订阅者、同一节点里订阅同一话题的几个订阅者）。不要改它；要改先拷贝。
- **过滤器** `std::function<bool(const T&)>` 决定一条消息要不要进队列，返回 `false` 的丢掉。它在投递消息的线程上运行：本进程的
  在发布者的线程，其它进程来的在节点的 IO 线程（这时同一节点里订阅同一话题的订阅者都在等它）。要短，不要在里面停止订阅者，
  也不要向它所在的话题发布。
- **回调组**（`CallbackGroup&`）决定哪些回调可以同时跑，见[回调组](#回调组)；不给就是节点的默认组。组必须比订阅者的最后一次回调活得久。
- **少收了多少**：`sub->lostMessageCount()`，以及选项里的 `on_message_lost`，见[选项](#选项)。只统计其它进程、其它机器的发布者。

---

## 执行器

订阅者的回调由执行器运行。四种执行器，按需包含对应的头文件：

| 执行器 | 回调顺序 | 线程 |
|--------|---------|------|
| `SingleThreadedExecutor` | 消息到达的顺序（每个订阅者里：同一线程发布的按发布顺序） | 运行它的那个线程 |
| `MultiThreadedExecutor(n)` | 互斥组内串行、组间并行；Reentrant 组不保证 | `n` 个工作线程（0 = 核数，至少 2） |
| `SeqOrderedExecutor` | 所有订阅者合在一起，按消息到达这个执行器的先后 | 运行它的那个线程 |
| `TimeOrderedExecutor(offset, clock)` | 按消息自己的时间，时钟过了 `时间 + offset` 才交付 | 运行它的那个线程 |

`exec.addNode(node)` 把节点交给执行器（包括节点里已经排着的消息）。一个节点同时只属于一个执行器：已经属于别的执行器时返回 `false`、
什么也不变（rclcpp 抛异常），先在那边 `removeNode()`。一个执行器可以有多个节点。

### 怎么驱动

```cpp
comm::SingleThreadedExecutor exec;
exec.addNode(node);

// (a) 执行器自己的线程：不用自己创建、停止、回收线程
exec.start();          // 立即返回；析构时自动停止并回收
// exec.stop(); exec.join();   // 要提前停下、并确认回调已经结束时

// (b) 占用当前线程
exec.spin();           // 直到别的线程或某个回调调用 exec.stop()，或节点所在的域被 shutdown

// (c) 自己的循环
while (running) {
    exec.spinOnce(10ms);   // 等到有回调要跑（最多 10 ms），只跑这一个
    // exec.spinSome();    // 或者：跑调用时已经就绪的，不等
    // exec.spinAll(5ms);  // 或者：一遍遍地 spinSome，直到某遍没跑东西或到 5 ms
}

// (d) 只有一个节点、没别的事
comm::spin(node);                  // 这次调用自己的执行器；node.stop() 或 shutdown 让它返回
comm::spinWhile(node, keep_going); // 同上，另外 keep_going 变 false 时返回（回调之间、至少每 10 ms 看一次）
```

| 调用 | 做什么 |
|------|-------|
| `spin()` | 一直跑回调，直到 `stop()` 或域被 shutdown |
| `spinOnce(timeout)` | 最多跑一个回调；没有就等，最多 `timeout`（负数 = 一直等，默认） |
| `spinSome(max)` | 跑调用时已经就绪的；跑的过程中新来的（包括回调里发布的）留给下一次；不等。每个回调前看 `max` 是否已过（0 = 不限，默认） |
| `spinAll(max)` | 一遍遍地 `spinSome()`，直到某一遍什么也没跑或 `max` 已过（0 = 不限） |
| `start()` | 在执行器自己的线程上 `spin()`；立即返回；那个线程还在跑时什么也不做 |
| `stop()` | 让 `spin()` 返回：正在跑的那个，或者——没有在跑的时——下一个。不等待；任何线程、任何回调里都可以调用 |
| `join()` | 等 `start()` 的线程离开 `spin()`；没有这个线程，或从它自己调用时立即返回 |
| `removeNode(node)` | 返回时执行器不再持有这个节点，也不在跑它的回调；队列里的消息留给下一个执行器 |

- **一个执行器同一时刻只有一个线程在运行**。别的线程正在里面时，`spin()` / `spinSome()` / `spinAll()` 立即返回、什么也不做
  （rclcpp 抛异常），`spinOnce(timeout)` 等它离开（最多 `timeout`）。从执行器自己的回调里调用这几个，立即返回。
- `stop()` 不会丢：在 `spin()` 开始之前调用，下一个 `spin()` 立即返回，所以
  `std::thread t([&] { exec.spin(); }); exec.stop(); t.join();` 一定会结束（rclcpp 的 `cancel()` 在没有 `spin()` 时会丢）。
  `start()` 从头开始，它之前的 `stop()` 不停它的线程。`spinOnce()` / `spinSome()` / `spinAll()` 不看 `stop()`。
- 执行器析构时先停止，等所有还在它里面的线程（`start()` 的，和别人调用的 `spin()` 等）离开，再放开它的节点。
- 只有这四种执行器。`ExecutorBase` 是它们共有的接口（可以用 `ExecutorBase&` 接收任意一种），不能派生自己的执行器。

### 回调组

与 rclcpp 相同，只对 `MultiThreadedExecutor` 有意义（另外三种本来就一个一个地跑）：

- **MutuallyExclusive**（每个节点的默认组就是一个）：组内同一时刻只跑一个回调，在哪个工作线程上不定。**不同的组同时跑**——
  两个节点各用默认组时，它们的回调可以并行。
- **Reentrant**：组内的回调同时跑，**同一个订阅者的回调也会同时在几个线程上跑**，先后不保证。
- `spin()` / `start()` 把回调交给工作线程；`spinOnce()` / `spinSome()` / `spinAll()` 在调用线程上跑（与 rclcpp 相同）。

```cpp
comm::Node node("cg_node", domain);

// MutuallyExclusive 组：组内回调严格串行执行（默认行为）
comm::CallbackGroup exclusive_group(node, comm::CallbackGroupType::MutuallyExclusive);

// Reentrant 组：组内回调允许并发执行
comm::CallbackGroup reentrant_group(node, comm::CallbackGroupType::Reentrant);

auto pub = node.createPublisher<int>("data");

// 将 Subscriber 关联到指定的回调组
auto sub1 = node.createSubscriber<int>("data",
    [](const int& v) { /* 可并行执行 */ },
    reentrant_group);

auto sub2 = node.createSubscriber<int>("data",
    [](const int& v) { /* 可并行执行 */ },
    reentrant_group);

auto sub3 = node.createSubscriber<int>("data",
    [](const int& v) { /* 串行执行 */ },
    exclusive_group);

comm::MultiThreadedExecutor exec(4);
exec.addNode(node);
exec.spin();
// sub1 和 sub2 的回调可能同时在不同线程上执行，sub1 自己的几条消息也可能同时在跑
// sub3 的回调同一时刻只有一个在执行（与 exclusive_group 里别的订阅者也不同时）
```

回调组在节点加入执行器之前或之后创建都可以；可以先于或晚于节点销毁（先于节点销毁时，组里剩下的订阅者被停止）。

### SeqOrderedExecutor

```cpp
#include <lux/communication/executor/SeqOrderedExecutor.hpp>

comm::SeqOrderedExecutor exec;
exec.addNode(node);
pub_a->publish(Cmd{1});
pub_b->publish(Cmd{2});
pub_a->publish(Cmd{3});
// 回调的顺序一定是 1、2、3，不论它们在哪个话题上
```

每条消息进入订阅者的队列时由执行器编号，执行器按编号交付。所以"顺序"是消息**到达这个执行器**的先后：本进程发布的就是发布的先后，
其它进程来的按到达的先后插在中间。被订阅者自己丢掉的（`keep_last`、`lifespan`）不会让执行器停下来等。

`exec.heldCount()`（等着前面编号的消息数）、`exec.stats()` / `resetStats()`（重排的统计）只能在运行这个执行器的线程上问
（它的回调里、两次 `spinSome()` 之间），或者在它停下之后。

### TimeOrderedExecutor

```cpp
#include <lux/communication/executor/TimeOrderedExecutor.hpp>

comm::TimeOrderedExecutor exec(std::chrono::milliseconds{20});   // 每条消息在时钟过了它的时间 20 ms 后交付
exec.addNode(imu_node);
exec.addNode(camera_node);
exec.start();
```

规则与 ROS 的 `message_filters::TimeSequencer` 相同，只是对执行器上的所有话题一起排：

- 消息在 `它的时间 + offset <= 时钟的现在` 时交付，按时间先后；时间相同的按到达先后。只看时钟，**不需要后来的消息把它推出去**。
- **比已经交付的那条还早的消息被丢弃**（它来得太晚，offset 没等到它），计入 `exec.lateMessageCount()`，第一次报告 `LateMessageDropped`。
  offset 要大于消息在路上可能耽搁的时间。
- 时钟默认是系统时钟（`system_clock`，纳秒）。消息的时间必须是同一个时钟的：与时钟差一天以上的报告一次 `ClockMismatch`
  （它会立即交付，或者永远不交付）。回放录制的数据时把播放器的时钟给它：
  `comm::TimeOrderedExecutor exec(offset, [&] { return player.now(); });`。时钟往回走（从头再放）时排序重新开始。
- `exec.setTimeOffset(d)` 在任何线程、运行中都可以调用；`exec.timeOffset()` 读。

**消息的时间**由消息自己说（`TimedMessage`，编译时决定）：

- 消息所在的命名空间里有 `uint64_t lux_message_time(const T&)`（参数相关查找），返回纳秒；或者
- 消息有一个叫 `timestamp` 的成员，它的类型有 `lux_message_time()`。内置的 `TimestampS` 有，所以带 `TimestampS timestamp`
  的结构体什么也不用写。

```cpp
namespace my {
    struct Scan { uint64_t taken_ns; /* ... */ };
    constexpr uint64_t lux_message_time(const Scan& s) { return s.taken_ns; }
}
```

说不出自己时间的消息，按执行器从订阅者取出它的那一刻的时钟排。

---

## 选项

三种选项都是普通的结构体，按字段赋值；不赋值的字段就是下表的默认值。

```cpp
comm::NodeOptions node_opts;
node_opts.reach = comm::Reach::Network;
node_opts.network.local_address = comm::platform::Ipv4Address{192, 168, 1, 10};   // 多网卡时选一块
comm::Node node("camera", comm::Domain::defaultDomain(), node_opts);

comm::PublisherOptions pub_opts;
pub_opts.qos.reliability       = comm::Reliability::Reliable;
pub_opts.qos.max_blocking_time = std::chrono::milliseconds{500};
pub_opts.shm.ring_slot_size    = 4 * 1024 * 1024;     // 一张图放得进一个槽位
pub_opts.shm.pool_size         = 256 * 1024 * 1024;
auto pub = node.createPublisher<Image>("camera/image", pub_opts);

comm::SubscriberOptions sub_opts;
sub_opts.qos.keep_last = 1;                           // 只要最新的
auto sub = node.createSubscriber<Image>("camera/image", on_image, sub_opts);
```

### NodeOptions

| 字段 | 默认 | 含义 |
|------|------|------|
| `reach` | `Reach::Machine` | 节点的端点最远到哪里 |
| `network.local_address` | 任意（`0.0.0.0`） | 节点的 socket 用的本机地址：在它上面监听、接收，组播经它所在的网卡收发。多网卡的机器上指定一块，决定在哪个网络上被发现和连接。`127.0.0.1` = 不出本机（防火墙不会询问） |
| `network.discovery_group` / `discovery_port` | `239.255.0.1` / `30000` | 发现用的组播组和端口；要互相发现的节点用同一组。一个进程（一个域）里第一个上网络的节点说了算，后来的不同会报告 `NetworkSettingsIgnored` |
| `network.same_machine_over_network` | `false` | 本机其它进程也经网络（不是共享内存）到达。只为在一台机器上测网络通路：测试里每个进程的每个节点都要设 |
| `network.udp_port` | `0`（任意） | 节点接收其它机器数据报的 UDP 端口，节点的订阅者共用 |
| `network.udp_receive_buffer` | `0`（4 MiB） | 那个 UDP socket 的接收缓冲，字节（以系统允许为限）；满了之后到的数据报丢失 |
| `network.heartbeat_interval` | `1000 ms` | 节点的发布者在每条 TCP 连接上多久 ping 一次订阅者；0 = 不 ping |
| `network.heartbeat_timeout` | `3000 ms` | 订阅者这么久没有任何动静，发布者断开它（它会重连） |
| `shm.poll_interval` | `100 µs` | 写端叫不醒 IO 线程时，多久看一次那条 ring；正常情况下不轮询 |

`NodeOptions::Network::loopbackForTesting()` = `local_address = 127.0.0.1` 加 `same_machine_over_network = true`：
在一台机器上测网络通路，不对外打开任何东西。

### PublisherOptions

| 字段 | 默认 | 含义 |
|------|------|------|
| `reach` | `Reach::Network` | 这个发布者的上限，实际取它和节点的较小者 |
| `encodings` | 空 | 向其它进程提供消息的哪些编码、按什么顺序（`codec::Format` 的列表）；空 = 这个消息在进程里有的全部，类型自带的在前 |
| `qos` | 见下 | `PublisherQoS` |
| `shm.ring_slot_count` | `16` | 到每个本机接收节点的 ring 有几个槽位 |
| `shm.ring_slot_size` | `1 MiB` | 每个槽位的字节数。放得进的消息直接写进槽位，放不进的写进数据池、槽位里只放引用 |
| `shm.pool_size` | `64 MiB` | 数据池的大小，发布者的全部本机订阅者共用（大消息只写一份） |
| `shm.huge_pages` | `false` | 数据池申请大页；系统给不出就用普通页 |
| `network.large_message_threshold` | `64 KiB` | 达到这么大的消息走 TCP，更小的走 UDP |
| `network.tcp_port` | `0`（任意） | 其它机器的订阅者连接的 TCP 端口 |

ring 和数据池都是大小的上限，不是占用：只有写到过的页占内存（小消息的一条 ring 约 64 KB）。

### SubscriberOptions

| 字段 | 默认 | 含义 |
|------|------|------|
| `reach` | `Reach::Network` | 这个订阅者的上限，实际取它和节点的较小者 |
| `encodings` | 空 | 接受其它进程的哪些编码、按什么偏好；空 = 这个消息在进程里有的全部 |
| `qos` | 见下 | `SubscriberQoS` |
| `on_message_lost` | 空 | 发现少收了其它进程发布者的消息时调用，参数是这次发现的条数；在节点的 IO 线程上运行，要短 |

### QoS

发布者和订阅者各有自己的 QoS（`QoS.hpp`）。两边都**不公布给对方，也不互相匹配**：任何发布者和任何订阅者都照常连接。

`PublisherQoS`（`PublisherOptions::qos`）——对**其它进程**里跟不上的订阅者怎么办：

| 字段 | 默认 | 含义 |
|------|------|------|
| `reliability` | `BestEffort` | `BestEffort`：没有空位的订阅者这一条收不到，丢了的数据报也不重发。`Reliable`：`publish()` 等它腾出空位；到其它机器的消息全部走 TCP |
| `max_blocking_time` | `5000 ms` | Reliable 时一次 `publish()` 最多等多久（不论在等几个订阅者，合计一个期限）。等满还没有空位的订阅者被放弃：本机的此后跳过、直到它又有空位，其它机器的断开连接（它会重连）；它少收的条数它自己看得到。订阅者的进程已经结束的立即放弃，`stop()` 立即结束等待 |
| `bandwidth_limit` | `0`（不限） | 发往其它进程的字节/秒。一条消息按它最大的编码计一次，不论发给几个订阅者。超出时 Reliable 等，BestEffort 不发往其它进程；比一秒的额度还大的消息在额度攒满时放行，之后的消息等它还清：平均速率不变 |

`SubscriberQoS`（`SubscriberOptions::qos`）——自己的队列留什么：

| 字段 | 默认 | 含义 |
|------|------|------|
| `keep_last` | `0`（全留） | 队列最多留几条；又来一条时丢最旧的 |
| `lifespan` | `0`（不限） | 在本订阅者队列里等了这么久（从到达这里算，不是从发布算）还没交付的，丢弃 |
| `deadline` / `on_deadline_missed` | `0` / 空 | 两个都设时：这么久没有消息到达，就调用一次 `on_deadline_missed`（每次中断一次，在节点的 IO 线程上） |

```cpp
// 可靠指令：发布者等跟不上的订阅者，最多 500 ms
comm::PublisherOptions cmd_opts;
cmd_opts.qos.reliability       = comm::Reliability::Reliable;
cmd_opts.qos.max_blocking_time = std::chrono::milliseconds{500};
auto cmd_pub = node.createPublisher<Command>("robot/cmd", cmd_opts);

// 心跳：100 ms 没有消息就告警
comm::SubscriberOptions hb;
hb.qos.deadline = std::chrono::milliseconds{100};
hb.qos.on_deadline_missed = [] { std::cerr << "heartbeat lost\n"; };
auto hb_sub = node.createSubscriber<Heartbeat>("robot/heartbeat", on_heartbeat, hb);
```

### 少收了多少

```cpp
comm::SubscriberOptions opts;
opts.on_message_lost = [](uint64_t lost) { std::cerr << "刚发现少收了 " << lost << " 条\n"; };
auto sub = node.createSubscriber<Pose>("robot/pose", on_pose, opts);
// ...
sub->lostMessageCount();   // 累计，只增不减
```

每个发布者给自己的消息逐条编号，订阅端看到编号跳了几个就记几条：

- 只统计其它进程、其它机器的发布者；同进程的订阅者不会少收。
- 经共享内存来的按顺序到，跳号立刻记。经网络来的可能互相超车：缺的号 50 ms 内到了不算；50 ms 后、或其后又来了 64 条还没到，才记。
- 流的末尾少了的不会被统计（要等这个发布者的下一条到了才知道）。
- 发布者断开期间（连接断了、发现暂时失去它）发的也算少收。
- 订阅者自己按 QoS 丢掉的（`keep_last`、`lifespan`、过滤器）不算。

---

## 跨进程、跨机器

到其它进程，消息必须变成字节，两端还必须认得出是同一种消息、用同一种写法。

### 两端认的是消息的名字

两端只有消息**名字**相同才连接（比的是名字的哈希）。名字按顺序取：

| 来源 | 写法 | 稳定性 |
|------|------|-------|
| 显式声明 | `LUX_COMMUNICATION_MESSAGE_NAME(my::Imu, "my/Imu");`（全局作用域，`TypeIdentity.hpp`） | 所有编译器、平台一致 |
| 类型自己声明 | 与类型同一命名空间的 `std::string_view lux_message_name(const T*)`；内置消息和 `message` 组件生成的消息都有 | 同上 |
| 默认 | `lux::cxx::type_name<T>()`，编译器对类型的拼写 | **只在同一工具链内一致** |

**两端用不同的编译器构建（例如 Windows 与 Linux 之间）时必须给消息声明名字**，否则名字对不上，两端不连接（各报告 `TypeMismatch`）。

### 用哪种字节

一个消息类型可以有几种写法（**编码**）。端点公布自己会哪些，发布者与订阅者**有共同的才连接**，没有就各报告一条 `NoCommonEncoding`。

类型**自带**的编码，什么都不用做：

| 类型 | 编码 | 说明 |
|------|------|------|
| 平凡可拷贝的结构体（`TriviallyCopyableMessage`） | `Native` | 内存里的字节就是消息。标识里带布局指纹（大小、对齐、字节序）：布局不同的两个构建不按字节互传 |
| 声明了 `lux_native_fingerprint()` 的类型 | `Native` | 语言上不算平凡可拷贝、但字节就是值的类型（全是定长 Eigen 成员的结构体等）；内置消息和生成的消息自动声明 |
| 提供 `lux_serialize` 等三个函数的类型 | `Custom` | 类型自己的写法，见下 |

其它编码属于某种**线上格式**（protobuf、flatbuffers，或你自己的）。程序链接那个格式库，在**创建端点之前**注册一次
（`codec::registerProtobuf()` 等，见 [codec/README.md](../codec/README.md)）；之后这个消息的端点就多提供这种编码。

**两端用哪一种**：发布者列表里订阅者也有的第一种（编码的开销在发布者这边，这样它的订阅者尽量落在同一种上，一条消息只编码一次）。
类型自带的字节编码在**同一台机器上排最前**（最省），**跨机器排最后**（注册格式就是为了可移植）。

| 发布者有 | 订阅者有 | 同机 | 跨机 |
|---------|---------|------|------|
| 自带、格式 A、格式 B | 自带、格式 B | 自带 | 格式 B |
| 自带、格式 A | 自带、格式 B | 自带 | 自带（两端布局一致时），否则不连接 |
| 格式 A | 格式 B | 不连接 | 不连接 |

用选项里的 `encodings` 可以收窄、重排一个端点的列表：

```cpp
comm::SubscriberOptions opts;
opts.encodings = {lux::communication::codec::kProtobuf};   // 这个订阅者只接受 protobuf
auto sub = node.createSubscriber<ImuS>("imu", on_imu, opts);
```

一个格式都不注册时，内置消息在同一台机器的进程间照常传递（结构体自带的字节），跨机器只在两端构建一致时可用。
没有任何编码的类型（例如只含 `std::string` 的结构体）仍然可以发布：进程内照常，其它进程的端点不与它连接。

### 类型自己的写法（`Custom`）

带动态数据、又不想引入序列化库的类型，在**与类型相同的命名空间、同一个头文件里**声明三个函数（`message/hooks.hpp`）：

```cpp
struct MyMsg {
    std::string name;
    std::vector<float> data;
};

size_t lux_serialized_size(const MyMsg& msg);
size_t lux_serialize(const MyMsg& msg, void* buf, size_t max);      // 返回写入的字节数，写不下返回 0
bool   lux_deserialize(MyMsg& msg, const void* buf, size_t len);    // 字节不是一条消息时返回 false

// 可选：两个构建写出的字节互不兼容时，让它们的编码标识不同
uint64_t lux_serialize_fingerprint(const MyMsg*);
```

- 凡是看得到这个类型的源文件都必须看得到这三个函数，否则同一个程序里会有两种 `Publisher<MyMsg>`。
- `lux_deserialize` 读的字节来自别的进程或机器：**里面的任何长度都不能直接相信**，先和剩余的字节数比较。

### 自己的格式

格式不必是库里带的。给它取一个 `codec::Format::User`（64）起的值，注册，再把它对每个消息类型的三个函数交给注册表：

```cpp
#include <lux/communication/TypeIdentity.hpp>     // messageName<T>()
#include <lux/communication/codec/Registry.hpp>
namespace codec = lux::communication::codec;

constexpr codec::Format kMine = codec::Format::User;

size_t mySize (const MyMsg&);
bool   myWrite(const MyMsg&, void* dst, size_t size);
bool   myRead (MyMsg&, const void* bytes, size_t size);

codec::registerFormat(kMine, "mine");                      // 名字用在诊断信息里
codec::bind<MyMsg>(lux::communication::messageName<MyMsg>(), codec::Codec{
    codec::EncodingId(kMine, /*指纹*/ 1),
    &codec::Typed<MyMsg>::measure<&mySize>,
    &codec::Typed<MyMsg>::write<&myWrite>,
    &codec::Typed<MyMsg>::read<&myRead>});
```

发送分两步：`measure` 给出字节数（可以在这一步构建到线程局部的缓冲里），`write` 把正好这么多字节写到目标位置。

### 网络

- `Reach::Network` 的节点打开 socket：每个发布者一个 TCP 监听端口，每个节点一个 UDP 端口（它的订阅者共用），端口随端点公告。
  对端的地址取公告包的来源地址，包里写的地址一律不用。桌面系统的防火墙会询问。
- 同一台机器的进程之间始终走共享内存，除非设了 `network.same_machine_over_network`。
- 发现用组播，出不了网段（跨路由器不行）；多网卡的机器用 `network.local_address` 选一块。
- 小消息走 UDP，没有重传：丢了就是丢了（订阅者数得到）。要不丢用 Reliable，全部走 TCP。

---

## 停止与销毁

发布者、订阅者、节点、执行器可以按任意顺序停止和销毁，执行器正在跑、其它线程正在发布时也可以。

| 操作 | 返回时保证 |
|------|-----------|
| `sub->stop()` / 释放订阅者的最后一份句柄 | 不再有消息进来；它的回调没有在跑，也不会再跑；执行器不再持有它。队列里没交付的丢弃 |
| `pub->stop()` / 释放发布者的最后一份句柄 | 之后的 `publish()` 什么也不做（`loan()` 仍给出消息，发布它等于归还）；其它进程的订阅者得知它离开；没有 `publish()` 还在向其它进程发送 |
| `node.stop()` / 销毁节点 | 对节点的每个发布者和订阅者做上面两件事，并停止 IO 线程；句柄仍然有效，只是不再起作用。`spin(node)` 返回 |
| `exec.removeNode(node)` | 执行器不再持有这个节点，也不在跑它的回调；队列里的消息留给下一个执行器。按序 / 按时间执行器已经取走、还在等顺序的消息丢弃 |
| 销毁执行器 | 停止，等所有还在它里面的线程离开，然后对每个节点 `removeNode()` |
| `domain.shutdown()` | 停止域里的每个节点和它们所在的执行器：`spin(node)`、`spinWhile()`、执行器的 `spin()` 都返回。之后在这个域里创建的节点一开始就是停止的（报告 `CreatedAfterShutdown`），握有这些节点的执行器 `spin()` 立即返回。不能撤销 |
| `comm::shutdown()` | 进程里所有的域，包括之后才创建的 |

`domain.ok()` / `comm::ok()` 在 shutdown 之后为 `false`：

```cpp
while (comm::ok())
    exec.spinOnce(100ms);
```

### 收到信号时退出

`shutdown()` 要加锁、要等节点停下，**不能在信号处理函数里调用**；库也不安装任何信号处理函数。让信号唤醒一个自己的线程，在那里调用：

```cpp
#include <csignal>
#ifndef _WIN32
#include <pthread.h>
#endif

int main()
{
#ifdef _WIN32
    // Windows 的 SIGINT 处理函数本来就在系统为它新建的线程上运行
    std::signal(SIGINT, [](int) { comm::shutdown(); });
#else
    // 在创建任何线程之前屏蔽，之后的线程（包括库的）都继承；信号只由下面这个线程收
    sigset_t sigs;
    sigemptyset(&sigs);
    sigaddset(&sigs, SIGINT);
    sigaddset(&sigs, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &sigs, nullptr);
    std::thread([sigs] {
        int sig = 0;
        sigwait(&sigs, &sig);
        comm::shutdown();
    }).detach();
#endif

    comm::Node node("app");
    // ...
    comm::spin(node);   // Ctrl-C 之后返回
}
```

### 不能做的事

- 在订阅者自己的回调里释放它自己的最后一份句柄（那是在销毁正在执行的对象）。要停就调用 `sub->stop()`：从自己的回调里调用时它不等这个回调，
  正在执行的这一次就是最后一次。回调里释放**别的**端点的句柄可以。
- 在过滤器里、或在节点 IO 线程上运行的回调（`on_deadline_missed`、`on_message_lost`）里调用 `stop()` / `removeNode()` 或释放句柄：
  它们要等的正是调用者自己。
- 在回调里销毁自己所在的节点，或销毁正在执行这个回调的执行器。
- 在两个线程上**同时**销毁一个节点和它的执行器，或一个节点和它的回调组（一方先结束即可）。
- 节点正在停止或销毁时在它上面创建端点。
- 在信号处理函数里调用 `shutdown()`。

---

## 诊断

库自己处理了、但使用者应该知道的情况——对端不连接、传输建不起来、消息被丢弃——都作为一条**诊断**报告。
默认每条在 stderr 打印一行，`setDiagnosticHandler()` 交给自己的日志（整个进程一个）：

```cpp
comm::setDiagnosticHandler([](const comm::Diagnostic& d) {
    // d.code：DiagnosticCode；d.severity：Info / Warning
    // d.node、d.topic：关于哪个节点、哪个话题（可能为空）；d.message：这种诊断的固定说明；d.detail：具体是谁、哪个端口、什么错误
    my_log(d.severity, "{} {}: {} ({})", d.node, d.topic, d.message, d.detail);
});
// comm::setDiagnosticHandler({});   // 恢复默认（stderr）；返回被替换的那个
```

- 处理函数在报告发生的线程上运行（发布线程、节点的 IO 线程、发现服务的线程）：要线程安全、不要长时间阻塞，
  不要在里面停止或销毁端点、节点、执行器。在处理函数里又产生的报告直接打印到 stderr；处理函数抛出的异常被吞掉。
- `setDiagnosticHandler()` 返回时，已经没有线程还在旧的处理函数里（调用者自己就在里面时除外）。
- 持续的情况只在开始时报告一次；消失之后再出现，再报告一次——但同一个情况一秒内最多报告一次：一秒内消失又出现的
  （比如数据池满、有空位、又满）先记下次数，一秒后它还在就报告，并说明这期间又出现了几次。
- `comm::printDiagnostic(d)` 是默认的那一行；`toString(code)` 给出代码的名字（`"SubscriberStalled"`）；
  `severityOf(code)` / `messageOf(code)` 给出级别和说明。

| 代码 | 级别 | 什么时候 |
|------|------|---------|
| `DiscoveryUnavailable` | W | 发现服务不可用，节点只在本进程内（`node.reach()` 为 `Reach::Process`） |
| `NoSharedMemory` | W | 平台没有进程间共享内存，`Reach::Machine` 的节点只在本进程内 |
| `NetworkInsteadOfSharedMemory` | I | 平台没有进程间共享内存，本机其它进程经网络到达（每个进程一次） |
| `CreatedAfterShutdown` | W | 节点创建时它的域（或整个进程）已经 shutdown，节点一开始就是停止的 |
| `NetworkSettingsIgnored` | W | 一个节点要的网络设置与进程里第一个上网络的节点不同，发现服务沿用第一个的 |
| `RegistryFull` | W | 发现注册表满了，其它进程找不到这个端点 |
| `MulticastSendFailed` / `MulticastListenFailed` | W | 发现用的组播发不出 / 收不到：其它机器找不到本进程 / 找不到其它机器 |
| `EncodingUnavailable` | W | 端点选项要的编码这个消息没有 |
| `TooManyEncodings` | W | 编码多于一次公告能装下的（4 种），后面的不公布 |
| `TypeMismatch` | W | 话题上的对端消息类型不同，不连接 |
| `NoCommonEncoding` | W | 与对端没有共同的编码，不连接 |
| `TopicNameTooLong` | W | 话题名超过 239 个字符，无法公告；端点只在本进程内可达 |
| `TcpListenFailed` | W | 发布者监听不了 TCP，其它机器的订阅者连不上它 |
| `ShmRingCreateFailed` | W | 给本机一个订阅者建 ring 失败（包括 `/dev/shm` 空间不够），它连不上 |
| `DataPoolCreateFailed` | W | 建不了数据池，大消息复制进每条 ring |
| `MessageUnencodable` | W | 一条消息写不出来（编码失败或超过 4 GiB），其它进程收不到它 |
| `MessageTooLarge` | W | 放不进 ring 槽位的消息在数据池不可用或满时被丢弃 |
| `DataPoolStalled` | W | Reliable：数据池满了 `max_blocking_time` |
| `SubscriberStalled` | W | Reliable：本机一个订阅者 `max_blocking_time` 都没取，之后跳过它直到它有空位 |
| `SubscriberProcessEnded` | I | 本机一个订阅者的进程结束了，不再发给它 |
| `UdpSocketFailed` | W | 节点开不了接收其它机器数据报的 UDP socket（它的订阅者只收得到走 TCP 的消息） |
| `ConnectFailed` | W | 连不上其它机器上的发布者（仍在重试） |
| `ShmRingOpenFailed` / `DataPoolOpenFailed` | W | 打不开发布者的 ring / 数据池 |
| `UnknownEncodingReceived` | W | 收到这个订阅者没有的编码的消息，丢弃 |
| `LateMessageDropped` | W | TimeOrderedExecutor：比已交付的还早的消息被丢弃（每个执行器第一次报告） |
| `ClockMismatch` | W | TimeOrderedExecutor：消息的时间与执行器的时钟差一天以上（每个执行器一次） |

---

## 注意事项

**哪些代码在哪个线程上跑**

| 代码 | 线程 |
|------|------|
| 订阅者的回调 | 执行器的线程（`spin()` 的调用者、`start()` 的线程，或 `MultiThreadedExecutor` 的工作线程） |
| 过滤器 | 本进程的消息：发布者的线程；其它进程的：节点的 IO 线程 |
| `on_deadline_missed`、`on_message_lost` | 节点的 IO 线程 |
| 诊断处理函数 | 报告发生的线程 |

IO 线程上的代码挡着同一节点所有跨进程的接收：要短，不要阻塞，不要停止端点。

**消息**

- 以指针拿到的消息可能与别的订阅者共用：不要改。
- 不要让异常逃出回调：库不捕获它们，在执行器自己的线程上（`start()`、`MultiThreadedExecutor` 的工作线程）会终止进程。
- 小消息（平凡可拷贝、不超过 128 字节，`SmallValueMessage`）在队列里按值存放；这个界限是常量，不是设置。
- 一个订阅者收到的、同一个线程发布的消息按发布顺序交付；不同线程发布的之间不保证先后。要跨话题、跨线程的全序用 `SeqOrderedExecutor`。
  经网络（UDP）来的消息可能乱序。

**丢消息与积压**

- 订阅者默认不限队列长度（`keep_last = 0`）。处理不过来时积压和延迟一起无限增长：面向控制的话题设 `keep_last`。
- BestEffort 发布者不等任何人：本机订阅者的 ring 默认只有 16 个槽位（与消息大小无关），发得比读得快时直接丢；UDP 丢包不重发。
  要不丢用 Reliable，并接受 `publish()` 会等。
- 没有"给后来者的历史"：订阅者被发现之前发布的消息它收不到。
- 打不开 UDP 端口的节点（报告 `UdpSocketFailed`）里，订阅者只收得到走 TCP 的消息：大消息和 Reliable 发布者的全部消息；BestEffort 的小消息收不到。

**跨进程、跨机器**

- 不同编译器构建的两端：给消息声明名字（`LUX_COMMUNICATION_MESSAGE_NAME` 或 `lux_message_name()`），否则不连接。
- 线上格式要在创建端点之前注册：端点在创建时定下自己提供哪些编码。
- 话题名最长 239 个字符；每个域每台机器最多 1024 个端点（注册表的容量）。
- 发现需要时间：同机几毫秒，跨机器可到一两秒。
- 被杀掉的进程留下的共享内存段（Linux 的 `/dev/shm`）要到下一个使用这个库的进程启动时才回收；别的 PID 命名空间（共享 `/dev/shm`
  的容器）留下的不动。共享 `/dev/shm` 但看不见彼此进程的两个容器互为"不同的机器"，经网络互通。

**执行器与性能**

- 执行器在等消息时先自旋一会儿再睡，最长约 160 µs（4096 次 `pause`）。自旋长度自适应：自旋等到了消息就加长，没等到就减半，
  睡下后很快被叫醒就重新开始自旋。消息密集时它基本不睡（占满一个核）；消息稀疏时（比如 1 kHz）自旋很快减到零，不白占 CPU。
- 节点的 IO 线程同理：读空了 ring 先自旋一会儿（最长 50 µs，同样自适应）再睡。一个进程里有多个接收节点、消息很密时，
  这让读端不必每条都被叫醒一次（Linux 上不这样时 8 个节点只有约 8 万条/秒，这样约 130 万条/秒）。
- 一条跨进程的消息到回调要唤醒两个线程（节点的 IO 线程，再到执行器线程）：低频率时延迟由线程唤醒决定，取决于机器的
  省电设置（CPU 越省电、睡得越深，唤醒越慢）：同机单程约 40–170 µs。
- 来自其它进程、大于 4 KB 的消息，回调拿到的对象用完（最后一个 `shared_ptr` 放开）后由订阅者留下，下一条消息直接读进去，
  内存和其中的缓冲（图像的像素）不再重新分配。只对"读入会完整覆盖旧对象"的类型这样做（原生格式的消息、内置图像；
  见 message/README.md 的 `ReadsIntoUsed`），每个订阅者最多留 3 个。所以不要在放开 `shared_ptr` 之后还通过别的指针用这个对象。
- 发布者跨进程发送的开销在发布者的线程上：编码、写 ring、发 socket。Reliable 时它还会在那里等。

**平台**

- Windows（MSVC 2022）、Linux（GCC / Clang）完整支持；macOS / BSD 不支持。
- Android：没有进程间共享内存。`Reach::Machine` 的节点退回本进程；`Reach::Network` 的节点与同一台设备上的其它进程经网络互通。
  息屏时 Wi-Fi 过滤收到的组播（除非应用持有 `WifiManager.MulticastLock`），发现不了别人；已建立的连接照常工作。
- 在 Linux 上用 ThreadSanitizer 跑使用这个库的程序时，带上 `TSAN_OPTIONS=suppressions=<源码>/node/test/tsan.supp`：
  它屏蔽 concurrentqueue 里两处不是竞争的报告。

---

## 完整示例：多传感器融合

```cpp
#include <chrono>
#include <cstdint>
#include <iostream>
#include <memory>

#include <lux/communication/Node.hpp>
#include <lux/communication/executor/TimeOrderedExecutor.hpp>

namespace comm = lux::communication;

struct ImuData   { double ax, ay, az, gx, gy, gz; uint64_t timestamp_ns; };
struct CameraFrame { int width, height; uint64_t timestamp_ns; /* pixels... */ };
struct FusedOutput { double x, y, z, roll, pitch, yaw; };

// 消息自己的时间（纳秒，执行器的时钟——默认系统时钟）：TimeOrderedExecutor 按它排序。
// 没有这两个函数的话，消息按执行器取出它们的时刻排，而不是按传感器打的时间戳。
constexpr uint64_t lux_message_time(const ImuData& m)     { return m.timestamp_ns; }
constexpr uint64_t lux_message_time(const CameraFrame& m) { return m.timestamp_ns; }

int main() {
    comm::Domain domain(1);

    // ── 传感器节点 ──
    comm::Node imu_node("imu", domain);
    comm::Node cam_node("camera", domain);

    auto imu_pub  = imu_node.createPublisher<ImuData>("/sensor/imu");          // BestEffort：不等跟不上的
    auto cam_pub  = cam_node.createPublisher<CameraFrame>("/sensor/camera");

    // ── 融合节点 ──
    comm::Node fusion_node("fusion", domain);

    comm::SubscriberOptions sub_opts;
    sub_opts.qos.keep_last = 1;                              // 只要最新的
    sub_opts.qos.deadline  = std::chrono::milliseconds{50};
    sub_opts.qos.on_deadline_missed = []() {
        std::cerr << "Sensor timeout!\n";
    };

    auto imu_sub = fusion_node.createSubscriber<ImuData>("/sensor/imu",
        [](const ImuData& d) {
            // IMU 预积分...
        },
        sub_opts);

    auto cam_sub = fusion_node.createSubscriber<CameraFrame>("/sensor/camera",
        [](std::shared_ptr<CameraFrame> frame) {
            // 视觉特征提取...
        },
        sub_opts);

    // ── 输出节点 ──
    auto fused_pub = fusion_node.createPublisher<FusedOutput>("/fusion/output");

    // ── 按时间戳排序执行 ──
    comm::TimeOrderedExecutor executor(std::chrono::milliseconds{20});
    executor.addNode(fusion_node);
    executor.start();

    // ... 传感器线程发布数据 ...

    // 清理（都可以省略：离开作用域时各自的析构函数会做同样的事）
    executor.stop();
    executor.join();
    imu_node.stop();
    cam_node.stop();
    fusion_node.stop();
}
```

这里的三个节点在同一个进程里；把传感器节点放到别的进程，代码不变（`ImuData` / `CameraFrame` 是平凡可拷贝的，自带编码）。
放到别的机器时把节点的 `reach` 设成 `Reach::Network`，并给两种消息声明名字（两端编译器不同时）。

---

## 速查

| 操作 | 代码 |
|------|------|
| 创建节点 | `comm::Node node("name");` / `comm::Node node("name", domain, options);` |
| 创建发布者 / 订阅者 | `auto pub = node.createPublisher<T>("topic", [opts]);` / `auto sub = node.createSubscriber<T>("topic", cb, [group], [opts], [filter]);` |
| 发布 | `pub->publish(msg);` / `pub->publish(std::make_shared<T>(...));` / `pub->emplace(args...);` |
| 借出就地填写 | `auto l = pub->loan(); l->x = 1; pub->publish(std::move(l));` |
| 订阅者数 | `pub->subscriberCount();`（`intraProcess…` / `interProcess…`） |
| 少收了多少 | `sub->lostMessageCount();` / `opts.on_message_lost` |
| 执行器 | `SingleThreadedExecutor` / `MultiThreadedExecutor(n)` / `SeqOrderedExecutor` / `TimeOrderedExecutor(offset)` |
| 驱动 | `exec.addNode(node); exec.start();` 或 `exec.spin();` 或 `exec.spinOnce(10ms);` / `spinSome()` / `spinAll(5ms)` |
| 只有一个节点 | `comm::spin(node);` / `comm::spinWhile(node, flag);` |
| 停止 | `sub->stop();` `pub->stop();` `node.stop();` `exec.stop(); exec.join();` `exec.removeNode(node);` |
| 结束一切 | `comm::shutdown();` / `domain.shutdown();`；`comm::ok()` / `domain.ok()` |
| 一段代码里把节点交给执行器 | `comm::ScopedNode lent(exec, node);` |
| 诊断交给自己的日志 | `comm::setDiagnosticHandler([](const comm::Diagnostic& d) { ... });` |
| 消息的名字 | `LUX_COMMUNICATION_MESSAGE_NAME(my::Msg, "my/Msg");` |

---

## 测试

`node/test/` 下的测试程序覆盖：进程内收发、四种执行器、QoS、运行中拆除（`lifecycle_test`）、只用公开头文件
（`public_headers_test`）、本文档的示例（`readme_examples_test`：最小示例、回调组、选项、多传感器融合、自己的格式、
收到信号时退出照原样编译，除最后一个外都运行）、多进程共享内存（`cross_process_shm_test`）、多进程网络（`net_path_test`，本机回环）、
发现、传输层。每个程序覆盖什么、多少项，见 [DESIGN.md](DESIGN.md#测试覆盖)。

