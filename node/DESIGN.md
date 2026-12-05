# lux-communication / node：设计与实现

这份文档讲 `node` 组件内部怎么工作：目录结构、消息流水线、发现、共享内存与网络通路的格式和规则、执行器的内核、性能数据和已知的限制。
怎么用见 [README.md](README.md)；那里的"注意事项"是使用者需要知道的部分，这里是它们的来由。

---

## 目录结构

```
node/
├── CMakeLists.txt              # 构建配置（target: node, namespace: lux::communication）
├── README.md                   # 用法
├── DESIGN.md                   # 本文档：设计与实现
├── include/                    # 公开头文件（安装的只有这些）
│   └── lux/communication/
│       ├── Node.hpp               # Node：创建 Publisher<T> / Subscriber<T>（内部状态在库里：Node::Impl）
│       ├── Publisher.hpp          # Publisher<T>：与消息类型有关的发布部分
│       ├── Subscriber.hpp         # Subscriber<T>：消息队列 + 回调
│       ├── LoanedMessage.hpp      # 借出一条消息就地填写（数据池或堆）
│       ├── NodeOptions.hpp        # Node 选项（reach；network：地址、发现、UDP、TCP 心跳；shm：轮询间隔）
│       ├── PublisherOptions.hpp   # Publisher 选项（reach、编码、QoS；shm：ring / 数据池；network：TCP 阈值和端口）
│       ├── SubscriberOptions.hpp  # Subscriber 选项（reach、接受的编码、QoS、on_message_lost）
│       ├── Reach.hpp              # 通信范围：Process / Machine / Network
│       ├── QoS.hpp                # PublisherQoS / SubscriberQoS / Reliability
│       ├── Domain.hpp             # Domain：通信空间；shutdown() / ok()（内部状态在库里：Domain::Impl）
│       ├── CallbackGroup.hpp      # 回调组（MutuallyExclusive / Reentrant）
│       ├── ExecutorBase.hpp       # 四种执行器共有的接口（addNode / spin… / start / stop）；ScopedNode
│       ├── MessageTraits.hpp      # TriviallyCopyableMessage、SmallValueMessage、TimedMessage（消息的时间）
│       ├── TypeIdentity.hpp       # 消息类型名 / 类型哈希（不依赖 RTTI）
│       ├── Diagnostics.hpp        # 诊断：DiagnosticCode、setDiagnosticHandler()
│       │
│       │   # 下面两个是上面几个类的基类，使用者通过派生类用到它们的公开成员
│       ├── PublisherBase.hpp      # 发布者里与消息类型无关的部分（实现在库内）
│       ├── SubscriberBase.hpp     # 订阅者里与消息类型无关的部分（实现在库内）
│       │
│       ├── detail/                # 不是接口：Publisher<T> / Subscriber<T> 这两个模板按值持有，所以随头文件一起安装
│       │   ├── Queue.hpp          # 并发队列（cameron314/concurrentqueue）
│       │   ├── FramePool.hpp      # 其它进程来的消息在被读出之前存放的帧
│       │   ├── MessageCache.hpp   # 订阅者留下的消息对象，下一条大消息直接读进去
│       │   ├── ExecEntry.hpp      # 交给按序 / 按时间执行器的条目
│       │   ├── TakeLimits.hpp     # 执行器一次从订阅者取多少
│       │   ├── Codecs.hpp         # 一个类型自带哪种编码（Native / Custom），加上注册表里的（接口在组件 codec）
│       │   ├── Hash.hpp           # FNV-1a 64-bit 哈希
│       │   ├── NoId.hpp           # “不在表里”的编号
│       │   └── EndpointKey.hpp    # 只有 Node 造得出来：发布者 / 订阅者只能经节点创建
│       │
│       ├── executor/              # Executor 变体
│       │   ├── SingleThreadedExecutor.hpp
│       │   ├── MultiThreadedExecutor.hpp
│       │   ├── SeqOrderedExecutor.hpp
│       │   └── TimeOrderedExecutor.hpp
│       └── platform/
│           ├── Ipv4.hpp           # IPv4 地址 / 端点（NodeOptions 的网络选项用）
│           └── PlatformDefs.hpp   # 单调时钟（进程号、进程存活、主机名在 pinclude 的 platform/Process.hpp）
│
├── pinclude/                      # 私有头文件（只有库自己和测试看得到，不安装）
│   └── lux/communication/
│       ├── IoThread.hpp           # 每个节点一个的 IO 线程（ring、socket、定时检查）
│       ├── NodeImpl.hpp           # Node::Impl：节点里有谁、所在的执行器、IO 线程、收件箱、发现服务
│       ├── DomainImpl.hpp         # Domain::Impl：话题表、域里的节点（shutdown 用）
│       ├── CallbackGroupImpl.hpp  # CallbackGroup::Impl：组里的订阅者、所属的节点（执行器指针留在 CallbackGroup 本身）
│       ├── ExecutorCore.hpp       # 执行器的内核：主循环、就绪队列、安全点请求；四种执行器的 Core 从它派生
│       ├── executor/              # SingleThreadedCore / MultiThreadedCore / SeqOrderedCore / TimeOrderedCore
│       ├── detail/                # Access（库经它拿到 Node / Domain / CallbackGroup / 执行器的内部）、TopicBase（进程内订阅者列表）、Gate、EventCount、ReorderBuffer、SeqSet、CpuRelax
│       ├── Inbox.hpp              # 节点的收件箱：同节点同话题的订阅者共用的通道
│       ├── PublisherRemote.hpp    # PublisherBase::Remote 的定义（三个源文件共用）
│       ├── PeerMatching.hpp       # 对端能不能连、走哪种传输、在哪个地址、用哪种编码
│       ├── DiscoveryBinding.hpp   # 发布者 / 订阅者共用的发现部分（公告、听对端、筛选、分到 SHM / Net）
│       ├── ChannelKind.hpp        # 传输类型枚举：Intra / Shm / Net
│       ├── TokenBucket.hpp        # 令牌桶限流器
│       ├── ShmError.hpp           # ShmError + ShmResult<T>（expected，不抛异常）
│       ├── Report.hpp             # 报告诊断（detail::report）、只报一次直到情况消失（detail::WarnOnce）
│       ├── discovery/             # 对等发现
│       │   ├── DiscoveryService.hpp
│       │   ├── DiscoveryServiceImpl.hpp # 发现服务的内部状态和各部分的函数（五个源文件共用）
│       │   ├── TopicEndpoint.hpp       # 唯一的端点记录 + Role
│       │   ├── EndpointId.hpp          # 端点身份：MachineId + ProcessId + 编号
│       │   ├── DiscoveryPacket.hpp     # Announce/Withdraw/Heartbeat 数据包
│       │   ├── MulticastAnnouncer.hpp  # 组播播报器
│       │   ├── RegistryNotify.hpp      # 注册表变更的跨进程唤醒（futex / 命名事件）
│       │   ├── ShmRegistry.hpp         # SHM 本地注册表
│       │   └── ShmRegistryDefs.hpp     # 注册表常量和布局
│       ├── transport/             # 传输层
│       │   ├── FrameHeader.hpp         # 48 字节帧头
│       │   ├── ShmRingBuffer.hpp       # SHM SPSC 环形缓冲布局
│       │   ├── ShmRingWriter.hpp       # 环形缓冲写端
│       │   ├── ShmRingReader.hpp       # 环形缓冲读端（RAII ReadView）
│       │   ├── ShmNames.hpp            # ring / pool 的可推导命名
│       │   ├── ShmDataPool.hpp         # SHM 大消息池
│       │   ├── ShmWake.hpp             # 唤醒另一个进程里读多条 ring 的线程
│       │   ├── IoReactor.hpp           # IO 反应器（epoll / IOCP）
│       │   ├── Handshake.hpp           # TCP 握手协议
│       │   ├── UdpTransportWriter.hpp  # UDP 发送（散射聚集）
│       │   ├── UdpTransportReader.hpp  # UDP 接收
│       │   ├── TcpTransportWriter.hpp  # TCP 监听 + 发送（含心跳）
│       │   ├── TcpTransportReader.hpp  # TCP 接收（含心跳响应）
│       │   ├── FragmentAssembler.hpp   # UDP 分片重组
│       │   └── NetConstants.hpp        # 网络常量
│       └── platform/
│           ├── SharedMemory.hpp   # SHM 创建/打开/映射
│           └── NetSocket.hpp      # UDP / TCP 套接字（实现一份，平台差异在 src/platform/NetSocketOs.hpp）
│
├── src/                           # 实现文件
│   ├── Node.cpp, Domain.cpp, TopicBase.cpp, CallbackGroup.cpp ...
│   ├── ExecutorBase.cpp           # 公开的执行器接口：转给内核
│   ├── ExecutorCore.cpp           # 执行器内核的实现
│   ├── PublisherBase.cpp          # 发布者：公告、连接、send()（取号，交给两条通路）、生命周期
│   ├── PublisherShm.cpp           # 发布者的共享内存通路：到本机各节点的 ring、数据池、等读端
│   ├── PublisherNet.cpp           # 发布者的网络通路：TCP 监听、心跳、发往各节点的数据报
│   ├── SubscriberBase.cpp         # 订阅者：发现、加入节点收件箱的通道、截止时间、生命周期
│   ├── Inbox.cpp                  # 节点收件箱：读 ring、TCP、数据报，编号与丢失，分发给成员
│   ├── executor/                  # 四种 Executor 实现
│   ├── discovery/                 # 发现服务实现：DiscoveryService.cpp（实例、工作线程、启停、查询）、
│   │                              #   DiscoveryListeners / MachineSide / NetworkSide / OwnEndpoints.cpp，
│   │                              #   ShmRegistry.cpp、MulticastAnnouncer.cpp、RegistryNotify*.cpp
│   ├── transport/                 # 传输层实现（各平台）
│   └── platform/                  # 平台实现（Win / Posix；套接字是一份）
│
└── test/                          # 测试
    ├── simple_test.cpp            # 基本发布/订阅
    ├── node_test.cpp              # 域隔离、多节点、性能基准
    ├── seq_order_test.cpp         # SeqOrderedExecutor 排序验证
    ├── timeorder_executor_test.cpp# TimeOrderedExecutor
    ├── unified_transport_test.cpp # 传输选择、类型标识、IoThread、进程内收发
    ├── qos_test.cpp               # QoS 行为测试
    ├── lifecycle_test.cpp         # 运行中停止 / 移除 / 销毁
    ├── public_headers_test.cpp    # 只用公开头文件：全部包含进来不靠私有头文件就能编译，接口够用
    ├── readme_examples_test.cpp   # README.md 的示例，编译并运行
    ├── executor_feature_test.cpp  # 执行器的各项功能
    ├── seq_order_wakeup_test.cpp  # SeqOrderedExecutor::spinSome() 的漏唤醒压力测试
    ├── test_support.hpp           # 测试共用的小工具
    ├── discovery_test.cpp         # 发现服务测试
    ├── shm_transport_test.cpp     # SHM Ring / Pool 读写测试
    ├── cross_process_shm_test.cpp # 多进程 SHM 发布/订阅端到端测试
    ├── net_path_test.cpp          # 多进程网络通路端到端测试（本机回环）
    ├── net_transport_test.cpp     # UDP / TCP / 分片测试
    ├── encoding_test.cpp          # 两个进程之间用哪种编码（用测试里注册的玩具格式）
    ├── loopback_optimization_test.cpp # Ring / DataPool 细节测试
    ├── transport_helpers.hpp      # 传输层测试的"一步做完"辅助函数（库里是分步做的，所以不在库里）
    ├── executor_benchmark_test.cpp    # 进程内吞吐基准（不是测试）
    └── shm_benchmark_test.cpp         # 跨进程延迟 / 吞吐基准（不是测试）
```

**分层：** `Publisher<T>` / `Subscriber<T>` 是模板，只包含与消息类型有关的部分（序列化、消息队列、回调）；
发现、共享内存、socket 这些与类型无关的逻辑在 `PublisherBase` / `SubscriberBase` 里，编译进库，对使用者不可见。
使用这个库只需要 `include/` 下的头文件；传输层、发现、平台抽象的头文件都在 `pinclude/`，不安装。

---

## 核心架构

### 1. 消息流水线

```
┌─────────────┐              ┌──────────────┐
│ Publisher<T> │─ publish() ──│  Topic       │── enqueue() ──┐
│              │              │  (Intra)     │               │
│              │              └──────────────┘               │
│              │                                             │    ┌──────────────┐
│              │─ SHM rings ──→ ShmRingWriter ───→ ShmRingReader ─→│ Subscriber<T>│
│              │                                             │    │              │
│              │─ UDP/TCP ────→ Transport Writers ──→ IoReactor ──→│  ordered     │
│              │                                             │    │  queue       │
└─────────────┘                                             │    │              │
                                                            ▼    │  callback()  │
                                          ┌──────────────┐  ◄────│              │
                                          │  Executor    │──────→ └──────────────┘
                                          │  (spin loop) │
                                          └──────────────┘
```

**Intra-process 路径：**
```
Publisher::publish(msg)
  → publishIntra(msg)
    → 遍历话题的订阅者列表                    // 只写发布者自己的计数器，不写共享缓存行
    → Subscriber::enqueue(msg)             // 内容过滤 → 由订阅者的执行器编号 → 无锁入队
      → CallbackGroup::notify()            // test_and_set + enqueueReady
        → Executor::ready_queue            // ConcurrentQueue
          → Executor spin loop → take() → invoke callback
```

**SHM 路径：**
```
Publisher::publish(msg)
  → PublisherBase::sendRemote()            // 没有跨进程订阅者时一次原子读后返回
  → 对每种有订阅者在用的编码：codec.measure(msg)，然后
    codec.write(msg, slot)                 // 写到 SHM Ring 槽位
                                           // （放不进槽位、或多订阅者的大消息：写入数据池，槽位里只放引用）
  → ShmRingWriter::commitSlot()            // 标记 Ready；读端的 IO 线程在睡眠时唤醒它

IoThread（睡眠，被写端唤醒）
  → 读出本节点所有订阅者的 ring
    → ShmRingReader::acquireReadView()
    → Subscriber<T>::deliverShared()       // 按帧头里的编码标识找到解码器；放在 shared_ptr 后的消息（≤ 4 KB、
                                           // 没有内容过滤）只把字节拷进一个循环使用的帧，由取它的执行器线程读成对象，
                                           // 对象在同一个线程上分配和释放（见 detail/FramePool.hpp）；其余在这里读成对象
                                           // ——读入会完整覆盖旧对象的类型（原生格式、内置图像）读进订阅者留下的旧对象，
                                           // 内存和像素缓冲不重新分配（detail/MessageCache.hpp）
    → enqueue(stored_msg_t<T>)             // 与进程内路径汇合
```

**网络路径：**
```
Publisher::publish(msg)
  → 小消息：UdpTransportWriter::send()    // 每个远端订阅者一个目的地址；散射聚集，超过 MTU 时应用层分片
  → 大消息 / Reliable：TcpTransportWriter::send()   // 发给握手时要了这种编码的连接

IoThread → IoReactor (epoll / IOCP)
  → UdpTransportReader::pollOnce() / TcpTransportReader::onDataReady()
    → Subscriber<T>::deliverShared()      // 按编码标识解码（同上：多数消息由执行器线程解码）
    → enqueue()                           // 与进程内路径汇合
```

### 2. 传输选择

传输层的选择由 `selectTransport(对端, LocalSide)`（`PeerMatching.hpp`）根据对端所在位置和本端的通信范围（`LocalSide`：本机的 `MachineId`、`reach`、节点的网络选项）决定；对端超出范围时返回"没有通路"：

| 对端位置 | 传输 | 需要的 `Reach` | 原因 |
|----------|------|----------------|------|
| 同进程（同一台机器上的同一个进程） | Intra | 任意 | 零拷贝，零序列化 |
| 同机器、不同进程（相同 `MachineId`） | SHM | `Machine` 及以上 | 纳秒级延迟，无网络栈开销 |
| 不同机器 | Net (UDP / TCP) | `Network`，且对端公告了端口 | 跨网络通信 |

**端点身份（`discovery::EndpointId`）：** 每个端点由 `(MachineId, ProcessId, index)` 标识，库里比较端点、给连接和数据池命名、核对存活都只用它。

- **`MachineId`**：能用共享内存互通的那些进程，也就是打开了同一个本机注册表的进程。注册表的创建者随机抽一个 64 位值存进注册表头，之后打开它的进程都读这个值。
  没有注册表的进程（Android）自己抽一个，自成一台“机器”，同一台设备上的其它进程和别的机器一样经网络找到它。
  不用主机名：安卓设备都叫 `localhost`，两个容器或两个 Windows 会话主机名相同却不共享 `/dev/shm`，两台机器也可能同名。主机名只用于提示信息。
  注册表按 PID 命名空间各有一张（名字里带 `/proc/self/ns/pid` 的 inode）：共享 `/dev/shm` 但看不见彼此进程的两个容器是两台“机器”，经网络互通。
  表里的条目靠进程号区分和判活，跨命名空间共用一张表的话，双方会互相把对方的条目当成死进程清掉。
- **`platform::ProcessId`**：进程号加上进程的启动时间（Linux 取 `/proc/<pid>/stat` 第 22 项，Windows 取进程创建时间）。`processAlive(ProcessId)` 因此能区分
  “还是原来那个进程”和“进程号已经给了别人”；读不到启动时间时退回只看进程号。
- **`index`**：同一进程里各端点的编号。同一进程订阅同一话题的两个订阅者是两个端点。
- **`tag()`**：把整个身份压成 64 位，用在没有更多空间的地方：帧头的 `publisher` 字段。
- **`ReceiverId`**（机器、进程、节点编号 `Node::index()`）：发布者的通道通到哪里。端点公告里带着它所在的节点（`TopicEndpoint::node`），
  同一节点里取同一种编码、走同一种传输的订阅者共用一条通道：一条 ring、一条 TCP 连接、每个数据报一份。TCP 握手里自报的是它的 `tag()`。

### 3. 对等发现 (Discovery)

发现服务实现节点间的自动感知，由两个子系统组成：

- **ShmRegistry**：每个 Domain 一个共享内存段，头部存本机的 `MachineId`，每个槽位存一个端点（进程号、进程启动时间、端点编号、话题、类型、角色……）。用于同机器跨进程的快速发现：后台线程阻塞在 `waitForChange()` 上，任何进程修改注册表都会立刻把它唤醒（Linux 用共享内存上的 futex 广播；Windows 为每个 generation 值使用一个只置位一次的命名事件），随后比对条目并产生 Discovered / Updated / Lost 事件。不轮询，也不使用任何 socket；空闲时线程每秒只醒一次，用于刷新心跳和清理崩溃进程留下的条目。
- **MulticastAnnouncer**：UDP 组播发送 Announce / Withdraw / Heartbeat 数据包，用于跨机器发现。只有 `Reach::Network` 的节点才会启用它（绑定组播端口）；组、端口和走哪块网卡来自 `NodeOptions::network`（见下）。带着本机 `MachineId` 的组播包会被忽略，同机节点只通过 ShmRegistry 发现。

整个库只有一种端点记录 `discovery::TopicEndpoint` 和一个角色枚举 `discovery::Role`；注册表的共享内存布局和组播数据包各自只在一个地方与它互相转换。

**生命周期：**
1. Publisher / Subscriber 构造时调用 `DiscoveryService::announce()`：登记到本机注册表；联网时当场发一个多播公告，
   另外两个（每隔 50 ms）由发现服务的线程补发，构造不等它们
2. 发布者和订阅者通往进程外的部分（`Remote`）都派生自 `detail::DiscoveryBinding`：它公告端点、听同一话题上另一种角色的对端，
   先筛掉不连的（消息类型不同、超出范围、没有共同编码；只在第一次发现时说明原因），再按传输分给 `shmPeerFound` / `netPeerFound`
   （离开时是 `shmPeerLost` / `netPeerLost`）——发布者为它建 ring 或数据报发送器，订阅者打开 ring 或连 TCP。
   同一个对端说自己有变化（发布者建好了 ring）时会再报一次"找到"，钩子自己保证只连一次
3. 跨机器：周期性 Heartbeat（2s），超时清理（6s）；同机器：注册表心跳（1s），进程已不存在的条目 2s 后清理
4. 端点析构时调用 `withdraw()`。撤销之后这个端点不会再有心跳或公告发出；收到撤销的一方在 12 s 内不理会它晚到的心跳、公告
   （网络重排的），已撤销的端点不会被加回来

- **话题名最长 239 个字符**（公告包与注册表能装下的）。更长的名字不公告，报告 `TopicNameTooLong`，端点只在本进程内可达。
- **监听者（`DiscoveryService::addListener`）**：回调在发现服务的线程上、不持任何锁地依次调用，事件按发生顺序一个一个送出。回调里
  可以增删监听者、新建或删除端点；慢的回调只推迟后面的事件。`removeListener()` 返回时这个监听者不会再被调用（它正在被调用时
  会等那次结束；在它自己的回调里移除时不等）。

**SHM 建链（发布者到每个接收节点、每种编码一条 ring）：**
- 发布者有自己的数据池，名字取自它的进程号和端点编号；ring 是发布者到一个节点的：同一节点里取同一种编码的订阅者共用它。
- ring 名是 `(domain, topic, 发布端点, 接收进程, 接收节点, 编码)` 的确定函数（`transport::shmRingName`），双方各自算出，不通过发现传递。
- 发布者发现订阅者 → 它的节点还没有这条 ring 就创建、`notifyUpdated()`，有了就把它记为这条 ring 的成员；订阅者在
  Discovered / Updated 事件里加入节点收件箱（`detail::Inbox`）里这个发布者的通道，没有就打开那条 ring。
- 订阅者走了只是成员少了一个；最后一个成员走了，发布者才放下 ring，节点也才关掉它。订阅者计数按成员算。
- 每个订阅者照旧各自公告、各自发现（范围和编码是它自己的）；公告内容在端点生命周期内不变，`EndpointLost` 只表示那一个端点下线了。
- 发布者放弃一条 ring 时在 ring 头里置 `closed` 标志。仍连着它的订阅者读完剩余消息后丢弃它，并改连发布者之后新建的同名 ring。
- ring 头里有一个"第几次创建"的计数（`incarnation`），每次在这个名字下创建都加一（Windows 上名字删不掉，重建会拿到同一个对象）。
  旧的读端看到计数变了就当 ring 已关闭，旧的写端不再写、也不去置新 ring 的 `closed`。POSIX 上删除名字时先确认名字下的对象还是
  自己打开的那个，不会删掉别人刚建的同名 ring。
- 打开 ring 和数据池时校验头部：就绪标记（原子，最后写）、版本、槽数是 2 的幂、槽大小是 8 的倍数且装得下槽头、整体不超出段。
- 创建前检查 `/dev/shm` 的剩余空间（POSIX），不够就不建（`ShmError::NoSpace`，报 `ShmRingCreateFailed` / `DataPoolCreateFailed`），
  而不是建好之后第一次写入时 SIGBUS。只是事先检查：检查之后空间被别人占掉，仍会在写入时出错。
- 节点关掉一条 ring 时（最后一个成员走了）在 ring 头里标明"读端走了"；发布者放下这条 ring 时把还没读的条目引用的数据池块还回去。
  同一节点马上又有订阅者要它时，重新打开并清掉这个标记。

**网络建链（`Reach::Network`）：**
- 发布者构造时监听一个 TCP 端口；节点在第一个走网络的订阅者创建时打开一个 UDP 端口（`network.udp_port`，0 = 任意），
  节点里所有订阅者共用，都在 `NodeOptions::network.local_address` 上；端点只公告端口（`TopicEndpoint::net_port`），不公告地址。一台机器不知道自己的哪个地址能被某个对端访问到，所以地址由接收方补上：取公告包的来源 IP（`net_address`）。包里写的任何地址都不会被采用，伪造的公告包不能把数据引到别处。本机的端点（经注册表发现）用本机的监听地址找到：`local_address` 是"任意"时为 127.0.0.1。
- 发布者发现远端订阅者 → 按它的节点和编码归入一条通道，记下节点的 UDP 地址；订阅者发现远端发布者 → 节点收件箱里这个发布者
  这种编码的通道还没有 TCP 连接就连它的监听并握手（同一节点同一编码只连一条）。
- 发送时小消息按接收节点逐个发 UDP（每个节点一份，节点收到后交给其中每个订阅者）；达到 `network.large_message_threshold` 的消息、以及
  Reliable 发布者的全部消息，走节点连上来的 TCP 连接。数据报按帧头里的话题、发布者和编码交给对应的通道。
- 走网络的端点在公告里标明 `networked`。打不开 UDP 端口的节点里的订阅者不公告端口、仍标明 `networked`：发布者照样为它建通道，
  只走 TCP。发布者监听失败时不公告端口，订阅者只收它的数据报。同机器（同一个 `MachineId`）的进程之间始终用共享内存。

**存活判定与重新登记：**
- 条目只在"心跳超过 2s 且进程已不存在"时被回收；进程号已经给了别的进程（启动时间对不上）也算不存在。进程存在但没有心跳（停在断点上、整机休眠）的条目会保留 60s，期间对端不会拆除连接；恢复运行后数据继续。
- 超过 60s 仍无心跳的条目无论进程是否存在都会回收（读不到启动时间时，进程号可能已被别的程序复用）。
- 进程每秒刷新心跳时会核对条目是否还是自己的。如果已被回收，它先丢弃自己对其他进程的全部认知（本地触发 `EndpointLost`，拆除所有 SHM 连接），再重新登记，双方像刚启动一样重新发现对方。
- 按槽位操作注册表（`touch` / `withdraw` / `heartbeat`）时都要带上端点本身；槽位已经换了主人时操作不生效。

**心跳机制（两层设计）：**
- **发现层**：组播 Heartbeat 用于检测远端节点存活
- **传输层**：TCP Ping/Pong（默认 1s 间隔，3s 超时）用于检测 TCP 连接健康（发布者一侧：3s 没有回应的订阅者被断开，它会重连）。订阅者一侧：连接被关闭或被重置（RST）都会立刻发现、0.5s 后重连（2026-12-01 起；原来重置的连接被当作仍然连着，IO 线程空转）；对方停住不发时，订阅者等发现层判定对方失去（跨机器 6s）。

---

## 核心组件详解

### Publisher\<T\>

```cpp
// 创建
auto pub = node.createPublisher<MyMsg>("topic/name", publish_options);

// 三种发布方式
pub->publish(msg);                        // 拷贝构造 (SmallValueMessage: 值传递)
pub->publish(std::make_shared<MyMsg>(…)); // 零拷贝 (shared_ptr 直传, 非 SmallValueMessage)
pub->emplace(arg1, arg2);                // 就地构造

// 借用一条消息就地填写 (仅限 TriviallyCopyableMessage)
auto loaned = pub->loan();                // 总是返回一条可填写的消息
loaned->field = value;
pub->publish(std::move(loaned));          // 送达所有订阅者，与 publish(msg) 等价
```

**组成：** `Publisher<T>` 本身只有与类型有关的部分——把消息交给本进程的订阅者，以及为其它进程提供序列化函数。
其余在 `PublisherBase`（实现在库内）：
- 话题引用和一个"正在遍历订阅者列表"的计数器 → Intra 路径
- 每个本机接收节点、每种编码一条 `ShmRingWriter`（成员是那个节点里的订阅者）
- `ShmDataPool` → 共享数据池（按需创建：消息放不进 ring 槽位、≥64KB 且有多个订阅者、或使用了 `loan()`）
- 一个 TCP 监听（远端节点连它，每个节点每种编码一条连接；同一节点重连时新连接替换旧的），每个远端接收节点一个 UDP 目的地址
- `TokenBucket` → 带宽限制（可选）
- 两个原子标志（有无跨进程 / 跨机器订阅者）→ 纯进程内时 `publish()` 不碰任何锁

### Subscriber\<T\>

```cpp
auto sub = node.createSubscriber<MyMsg>(
    "topic/name",
    [](const MyMsg& msg) { /* 处理消息 */ },     // 或 [](std::shared_ptr<MyMsg> msg) { … }
    callback_group,     // 可选：指定回调组（引用）；不给就是节点的默认组
    subscribe_options,  // 可选：QoS 参数
    content_filter      // 可选：内容过滤器
);
```

**内部队列：** `moodycamel::ConcurrentQueue<Item>`，其中 `Item` 包含：
- `uint64_t seq` — 在所属执行器交付顺序里的序号（入队时没有执行器则为 0，被取走时再编）
- `uint64_t queued_ns` — 入队时的单调时钟（仅 lifespan > 0 时采集）
- `stored_msg_t<T> msg` — SmallValueMessage 为 `T`，否则为 `shared_ptr<T>`

### Executor 变体

| Executor | 回调顺序保证 | 线程模型 | 适用场景 |
|----------|------------|----------|---------|
| **SingleThreadedExecutor** | FIFO（按 notify 顺序） | 单线程 | 通用、最低延迟 |
| **MultiThreadedExecutor** | 互斥组内串行、组间并行；Reentrant 组无保证 | 线程池（默认与核数相同） | 高吞吐、CPU 密集回调 |
| **SeqOrderedExecutor** | **严格全局序列号顺序** | 单线程 | 多 Topic 消息需要全序 |
| **TimeOrderedExecutor** | 按消息时间排序，时钟过了时间 + offset 才交付 | 单线程 | 传感器融合、回放 |

**SeqOrderedExecutor 内部：**
- 环形缓冲（1024 槽，O(1)；槽就是条目本身，序号 0 表示空）存放序号临近的条目；比环形窗口更靠后的条目放进一个按序号排序的堆，轮到时取出
- 每一轮：每个有消息的订阅者交出最多 32 条（轮到它时当场取，不留到后面），然后从下一个序号起连续的全部执行
- 上一次交出的最后一个序号已经比下一个序号超前 128 以上的订阅者，这一轮只交 1 条，等持有下一个序号的订阅者赶上 → 保持 reorder 窗口较小
- 订阅者的队列对每个发布线程各自保序、彼此之间不保序；按序执行器取消息时在各发布线程之间轮转，所以队列积压再长，下一个序号也总能被取到
- 已编号但被丢弃的消息（keep_last 裁剪、lifespan 过期）由订阅者通过 `ExecutorCore::skipSeq()` 归还序号，执行器遇到时直接跨过，不会等待；归还的序号存成分页位图（每个序号一位，一页 32768 个，整页都归还了只留一个计数），归还一个只要几纳秒，与归还的顺序无关

**主循环（所有 Executor 共享）：** 公开的 `ExecutorBase` 和四个执行器类只是接口，各自持有一个库内的内核。循环在内核 `ExecutorCore`（私有头文件）里，四种内核只提供两个钩子：`onReady(sub)`（轮到一个订阅者：
单线程执行器直接 `take()`；多线程执行器在 `spin()` 里把轮次交给线程池（队列不设上限；互斥组同一时刻只交出一个轮次，组忙时就绪的订阅者在组里排队，轮次结束的工作线程接着交出下一个；Reentrant 组的轮次取出第一条消息就把订阅者放回就绪队列，别的工作线程可以同时取它后面的消息；工作线程经一道"门"进入订阅者，执行线程处理请求时关门，只等门里的，在等请求的工作线程先出门；还没开始的轮次在它的订阅者被丢掉时作废）；按序执行器取最多 32 条放进重排缓冲；
按时间执行器取出放进按时间的堆）和 `runHeld()`（一轮之后，跑手里已经到期的：按序执行器从下一个序号起连续的、按时间执行器
时间 + offset 不晚于时钟的）；按时间执行器还有 `nextDue()`，循环睡眠不超过手里最早一条的到期时刻。一轮是：
```
round():  servicePending()                               // 其它线程的请求
          从就绪队列取出现在排着的订阅者（最多 64 个）       // 每个这一轮一次
          对每一个：[stop() 了 / 这次调用的回调数或时间用完 → 把剩下的放回就绪队列，返回]
                    onReady(sub);  servicePending()
          runHeld()
spin():         round(); 看 stop()；等门铃（不超过 nextDue()），取一个，下一轮先给它；循环。每个轮次最多 1024 个回调
spinOnce(t):    回调额度 1；round()，还没跑就等门铃（最多到 t 和 nextDue()），再来
spinSome(max):  一遍：调用时就绪队列里的订阅者各一个轮次，每个取它轮到时已排着的全部；时间到就停
                按序执行器例外：轮次仍按节流（每轮每个订阅者 32 条，领先太多时 1 条），一遍里多轮，
                直到这一遍开始前编了号的都交付了（或卡在一个还没到的号上）——一次取空会让几乎全部消息落到重排环之外
spinAll(max):   spinSome 的一遍又一遍，直到某一遍没跑回调或时间到
```
一个订阅者轮到之后还有消息，就重新排进就绪队列，排在已经在等的订阅者后面：下一轮才再轮到它。所以发布一直快于处理时，
同一执行器的其它订阅者每一轮都轮得到，`stop()` 和其它线程的请求（`removeNode()`、停止订阅者）在两个订阅者之间就会被处理。
取出来还没轮到的订阅者记在 `round_` 里，请求要丢掉一个订阅者（`drop()`）时把它从 `round_` 里清掉。

**就绪队列与门铃（所有 Executor 共享）：**
```
enqueueReady(sub):   ready_queue_.enqueue(sub);  doorbell_.signal()     // 执行器醒着时只是一次原子加
waitOneReady():      spin_ 次（自适应，0–4096）{ doorbell_.tryWait() → 取一个，spin_ 加倍；cpuRelax() }，没等到 spin_ 减半
                     doorbell_.wait()                                   // 内核里睡
                     取一个（可能为空：wakeup()、stop()、别的线程的请求）
```
门铃是 `moodycamel::LightweightSemaphore`：每个入队一个令牌，每次 `wakeup()` 一个。生产者和执行器改的是同一个计数，
不需要额外的屏障，也就没有"执行器刚要睡、生产者以为它醒着"的窗口；自旋期间 `wakeup()` / `stop()` 也立刻看得到。
令牌可能比队列里的条目多（条目被取走时它的令牌还没到、`wakeup()`、`stop()`、`removeFromReadyQueue()`），代价只是醒来看一眼空队列；不会比条目少：
等待拿到令牌时也取走一个条目，一轮里取条目时顺手拿掉它的令牌。

**每轮有上限（所有 Executor 共享）：** 执行器轮到一个订阅者时最多取 1024 条消息，剩下的排到下一轮。发布速度长期超过
处理速度时，队列会一直增长（订阅者默认 `keep_last = 0`），但同一执行器上的其它订阅者照常被服务，`stop()` / `removeNode()` 也照常返回。

**运行中拆除（所有 Executor 共享）：**

发布者、订阅者、节点、执行器可以按任意顺序停止和销毁，执行器正在 spin、其它线程正在发布时也可以。
句柄就是所有权：最后一份句柄释放时端点被停止并销毁；句柄可以比节点活得久，也可以在另一个线程上与节点同时释放。

| 操作 | 返回时保证 |
|------|-----------|
| `Subscriber::stop()` / 释放订阅者的最后一份句柄 | 不再有消息进入该订阅者；它的回调没有在运行，也不会再运行；执行器不再持有它的任何引用；队列里未交付的消息被丢弃，序号已归还 |
| `Publisher::stop()` / 释放发布者的最后一份句柄 | 此后的 `publish()` / `emplace()` 什么也不做（`loan()` 仍然给出消息，发布它等于归还）；其它进程的订阅者得知它已离开；没有 `publish()` 还在向其它进程发送，发布者不再使用它的节点 |
| `Node::stop()` / 销毁节点 | 对节点的每个发布者和订阅者做上面两项，并停止 IO 线程；句柄仍然有效，只是不再起作用 |
| `exec.removeNode(node)` | 执行器不再持有该节点订阅者的任何引用，也不在运行它们的回调；订阅者队列里的消息留给下一个执行器 |
| `exec.addNode(node)` | 节点加入之前已经排队的消息也会被交付；节点已经属于另一个执行器时返回 `false`、什么也不变（先对那个执行器 `removeNode()`） |
| 销毁执行器 | 先停止，并等到没有任何线程还在它的 `spin()` / `spinSome()` / `spinOnce()` 里（包括 `start()` 的线程）；然后等同于对它的每个节点调用 `removeNode()` |

- 从订阅者自己的回调里调用 `stop()` 不会等待该回调，正在执行的这一次就是最后一次。
- 回调里可以释放**别的**订阅者或发布者的句柄；不要在订阅者自己的回调里释放它自己的最后一份句柄（那是在销毁正在执行的对象），要停就调用 `stop()`。
- 几个线程同时对同一个订阅者或发布者调用 `stop()` 时，每个调用都在停止完成之后才返回。
- `Publisher::stop()` 被调用时已经在向本进程订阅者交付的那一次 `publish()` 会交付完，这不涉及发布者的节点；向其它进程发送中的 `publish()` 则由 `stop()` 等它结束——但在等 ring / 数据池 / TCP 连接腾出空位的那一次立刻停止等待（2026-12-01 起；原来 `stop()` 要跟着等满 `max_blocking_time`）。正被限流（`bandwidth_limit`）的 `Reliable` 发布不在此列，它不碰节点，`stop()` 不等它。
- 按序执行器（`SeqOrderedExecutor`、`TimeOrderedExecutor`）在 `removeNode()` 或销毁时，已经从订阅者取走、还在等待顺序的消息会被丢弃；另外两种执行器不暂存消息，没有这种丢失。
- 不要在 ContentFilter 里、或在节点 IO 线程上运行的回调（`on_deadline_missed`）里调用 `stop()` / `removeNode()` 或释放句柄：它们要等的正是调用者自己。ContentFilter 里也不要向它所在的话题发布。
- 自己创建的 `CallbackGroup` 可以在节点加入执行器之前或之后创建，可以先于或晚于节点销毁（先于节点销毁时，仍在该组里的订阅者会被停止）。但不要在两个线程上同时销毁回调组和它的节点。
- 不要在节点停止或销毁的同时在它上面创建发布者或订阅者。
- 一个话题的全部发布者和订阅者都销毁之后，可以再次创建同名话题。
- 回调里销毁自己所在的节点、或销毁正在执行这个回调的执行器，都不受支持。
- `exec.stop()` 可以从任何回调里调用，包括 `MultiThreadedExecutor` 线程池上的回调。

实现上有三处配合：
- **执行器的安全点。** 执行器线程在"不持有任何订阅者"的位置（循环的两轮之间）处理其它线程提交的请求；没有线程在运行执行器时，请求方直接代为执行。回调里如果要等别的线程（例如释放一个正被 `removeNode()` 访问的订阅者），等待期间也会处理这些请求，所以不会互相等死。平时的开销是每轮循环一次原子读。
- **订阅者离开话题时等待进行中的发布。** 每个发布者有一个自己的计数器，遍历订阅者列表期间加一；订阅者离开时关上"闸门"、等所有计数器归零、换掉列表、再开闸。发布路径上只写发布者自己的缓存行。
- **遍历端点时钉住它。** 节点、回调组、执行器遍历端点时给每个端点记一个访问计数，端点的析构等访问者离开后才继续。

### 编码系统

`node` 不认识任何序列化库，也不认识任何线上格式。编码的接口和注册表在组件 `codec` 里（`lux/communication/codec/`，见 [`codec/README.md`](../codec/README.md)），`node` 链接它；各种格式是这个接口的实现，各自是独立的库，由程序在运行时注册进来，`node` 不链接它们：

| 内容 | 位置 |
|------|------|
| `Codec`：一种编码对一个 C++ 类型的三个函数（`measure` / `write` / `read`），类型擦除成普通函数指针 | `codec/Codec.hpp` |
| `EncodingId`：格式（8 位）+ 指纹（56 位），随发现信息公布、随每一帧传递 | `codec/Codec.hpp` |
| `choose()`：发布者与订阅者用哪一种 | `codec/Codec.hpp` |
| `registerFormat()`：一种格式的编号和名字；注册的先后就是优先顺序 | `codec/Registry.hpp` |
| `bind()` / `boundCodecs()`：进程内"哪个消息有哪些编码"的表，按消息名和 C++ 类型查找 | `codec/Registry.hpp` |

端点创建时把自己提供的编码定下来（`detail::codecsOf<T>()`：类型自带的，然后是注册表里的，按格式注册的顺序；再按选项里的 `encodings` 筛选和排序），最多 4 种，写进发现信息。之后：

- **发现**：对端出现时先比消息名的哈希，再用 `choose()` 找共同的编码；没有就不连接并报告。
- **发布**：每个对端记着和它商定的编码。`send()` 先对每种在用的编码各 `measure` 一次，再按编码分组发送：共享内存每个接收节点（每种编码）一条 ring、UDP 每个接收节点一个发送器，都按组过滤；TCP 的每条连接在握手时说明自己要哪种编码。
- **接收**：帧头带着完整的编码标识，订阅者据此找解码器；找不到（对端换了构建）就丢弃并报告一次。
- **借出的消息**（`loan()`）在数据池里就是对象本身，只对用 `Native` 的订阅者免拷贝；其它订阅者照常编码。

编码标识里的**指纹**区分同一格式下互不兼容的写法：

| 格式 | 指纹 | 含义 |
|------|------|------|
| `Native` | 结构体的大小、对齐、字节序；内置消息还包括每个字段的名字、类型、偏移 | 布局完全一致才通 |
| `Custom` | `lux_serialize_fingerprint()`，没有则为 0 | 由类型自己决定 |
| 注册的格式 | 由格式自己决定：能读别的版本写出的字节的格式不需要（0）；按位置找字段的格式用模式文件的哈希 | 见各格式的说明 |

没有任何编码的类型（例如只含 `std::string` 的结构体）仍然可以发布：进程内照常，别的进程里的端点因为"没有共同编码"而不连接。

### 类型标识（不使用 RTTI）

跨进程的两端只有在**类型哈希一致**时才会建立连接；不一致时不连接，并在两端各打印一条说明（话题、对端进程、双方的类型名）。库本身不使用 `typeid` / `dynamic_cast`，可以在关闭 RTTI 的情况下编译。

类型名按以下顺序确定（`TypeIdentity.hpp`）：

| 来源 | 稳定性 | 用法 |
|------|--------|------|
| 显式声明的名字 | 所有编译器、平台、构建都一致 | `LUX_COMMUNICATION_MESSAGE_NAME(my::Imu, "my/Imu");` |
| 类型自己声明的名字 | 同上 | ADL 函数 `std::string_view lux_message_name(const T*)`；内置消息的结构体由生成的 `.meta.h` 声明，名字就是消息名（在每种线上格式里也是这个名字） |
| `lux::cxx::type_name<T>()` | **只在同一工具链内一致**（MSVC / GCC / Clang 对类型名的拼写不同） | 默认，什么都不用写 |

类型哈希就是消息名的 FNV-1a，只回答"是不是同一种消息"。"怎么写成字节"由编码负责（见上一节）：名字相同但结构体布局不同的两个构建，`Native` 编码的指纹不同，所以不会按字节互传；它们若都注册了同一种可移植格式，仍然可以通信。

> 两端用不同编译器构建（例如 Windows 与 Linux 之间）时，必须给消息类型声明名字，否则默认名字不一致，两端不会连接。

### 错误处理（不抛异常）

库自己的代码不抛出、也不捕获异常。可能失败的操作返回 `ShmResult<T>`（即 `lux::cxx::expected<T, ShmError>`）：

```cpp
auto ring = transport::ShmRingReader::open(name);
if (!ring) {
    if (ring.error() == ShmError::NotFound) { /* 还没建好，稍后再试 */ }
    else                                    { /* 真的出错了：toString(ring.error()) */ }
}
```

- `ShmRingWriter::create()`、`ShmRingReader::open()`、`ShmDataPool::create()` / `open()`、`ShmRegistry::open()`、`DiscoveryService::getInstance()` 都是这种形式，没有会失败的公开构造函数。
- 库已经处理、但使用者应该知道的问题（拒绝连接的对端、建不起来的传输、丢弃的消息）作为诊断报告（`Diagnostics.hpp`，见"诊断"）：默认打印到 stderr，前缀为 `[lux::communication]`，可以用 `setDiagnosticHandler()` 接走。
- 发现服务不可用时（例如平台没有命名共享内存），`Node` 不会失败，而是降级为 `Reach::Process` 并报告 `DiscoveryUnavailable`；实际范围可以用 `node.reach()` 查询。
- 标准库自身的异常（内存分配失败、创建线程失败）以及用户回调里抛出的异常不在此列，库不会拦截它们。

### SmallValueMessage 优化

```cpp
template<typename T>
concept SmallValueMessage =
    TriviallyCopyableMessage<T> &&   // 平凡可拷贝、标准布局、不是指针
    sizeof(T) <= kSmallValueMessageMaxSize;          // 128：常量，不是设置（它决定 Subscriber<T> 的布局）
```

当 `T` 满足 `SmallValueMessage` 时：
- **Publisher** 直接按值传递，不调用 `std::make_shared`
- **Subscriber 回调** 写成 `void(const T&)` 时直接拿到队列里的值；写成 `void(std::shared_ptr<T>)` 时库为它装箱一次
- **内部队列** 存储 `T` 值而非 `shared_ptr<T>`
- **性能影响**：消除堆分配和原子引用计数，对 `int`/`double` 等小类型吞吐提升约 138%

---

## QoS 系统

### 参数

```cpp
struct PublisherQoS {                                    // PublisherOptions::qos
    Reliability reliability = Reliability::BestEffort;  // BestEffort | Reliable
    std::chrono::milliseconds max_blocking_time{5000};   // Reliable：一次 publish() 等没空位的订阅者，合计最多多久（不论几个）
    size_t bandwidth_limit = 0;                          // 发往其它进程的字节/秒（0 = 不限）
};

struct SubscriberQoS {                                   // SubscriberOptions::qos
    size_t keep_last = 0;                                // 队列最多留几条，满了丢最旧的（0 = 全留）
    std::chrono::milliseconds lifespan{0};               // 在本订阅者队列里最多等多久（0 = 不限）
    std::chrono::milliseconds deadline{0};               // 多久没收到消息就调用 on_deadline_missed（0 = 不监控）
    std::function<void()> on_deadline_missed;
};
```

两边的 QoS 都不公布给对方，也不互相匹配：一个 BestEffort 的发布者和任何订阅者都照常连接。
没有预设：每一边要设的通常只有一两个字段。

### QoS 行为

| 特性 | 实现方式 |
|------|---------|
| **keep_last** | 入队时若 `queue.size_approx() > keep_last` 则弹出最旧消息，并把它的序号归还给执行器 |
| **lifespan** | 出队时检查 `now - item.queued_ns > lifespan`（入本订阅者队列的时刻）则丢弃，并把它的序号归还给执行器 |
| **deadline** | IoThread 周期检查 `now - last_message_time > deadline`，触发 `on_deadline_missed` 回调 |
| **bandwidth_limit** | Publisher 通过 `TokenBucket` 限流（每条消息按最大的编码计一次，不论发给几个订阅者）；比桶还大的消息在桶满时放行、让桶欠账，后面的消息等欠账还清——平均速率不变，也没有等不到的消息；Reliable 时等待，BestEffort 时不发往其它进程 |
| **ContentFilter** | 入队前调用 `content_filter_(msg)`，返回 false 则跳过 |

---

## SHM 传输详解

### Ring Buffer 布局

```
┌───────────────────────────────── SHM 段 ─────────────────────────────────────┐
│ Writer (64B)            │ Reader (64B)    │ Wake (64B)                         │
│  magic ("LUXQ"), version│  read_seq       │  读端唤醒通道的名字                   │
│  slot_count, slot_size  │  gone           │  generation                        │
│  write_seq, closed,     │                 │  refused                           │
│  incarnation            │                 │                                    │
├─────────────────────────┴─────────────────┴────────────────────────────────────┤
│ Slot 0: [SlotHeader(16B)] [FrameHeader(48B)] [Payload...]                    │
│ Slot 1: [SlotHeader(16B)] [FrameHeader(48B)] [Payload...]                    │
│ ...                                                                          │
└──────────────────────────────────────────────────────────────────────────────┘
```

**SlotHeader 状态机：** `Free → Ready → Reading → Free`（写端提交时置 Ready，再推进 write_seq；读端看到 write_seq 时槽已是 Ready）

**默认参数：**
- 16 个 slot，每个 1MB → 总计约 16MB / Ring。这是大小上限，不是占用：段创建时不预先写满，只有写到过的页才占内存
  （64 字节的消息每个槽只碰一页，一条 ring 实际约 64 KB）
- 消息放得进槽位时直接写入槽位；放不进槽位，或 ≥64KB 且有多个订阅者时，写入 ShmDataPool，槽位里只放引用
- ring 或数据池满了：BestEffort 发布者丢弃这条消息（既放不进槽位、数据池又不可用的报告 `MessageTooLarge`，数据池又有空位之前只报一次）。
  Reliable 发布者等读端腾出空位（先让出 CPU，2 毫秒后改为每次睡 1 毫秒），只要读端进程还在：
  - 每隔 10 毫秒问一次操作系统读端进程是否还在（`platform::processAlive`）；不在了就立刻放弃它，把它 ring 里
    没读的数据池引用还回去，并把它从发送列表里拿掉（报告 `SubscriberProcessEnded`），不用等发现服务 5 秒后才回收它的注册。
  - 进程还在、却等满 `max_blocking_time`（默认 5 秒）都没腾出空位（比如停在断点上）：这一条它收不到，之后
    发给它的消息不再等、直接跳过，直到它的 ring 又有空位（报告 `SubscriberStalled`；有了空位之后再卡住会再报告）。它少收的条数它自己看得到（`lostMessageCount()`）。
  - 数据池满时同样等，同样检查各读端进程是否还在；等满 `max_blocking_time` 之后（报告 `DataPoolStalled`），后面的消息不再等池，直到又分配到块。
  - 等待期间只持有"写 ring / 数据池"的锁，发现服务增删订阅者用的是另一把锁，不会被卡住。
- 读端对槽位里声明的长度做上限校验，不会读出槽位之外

**唤醒：** 一个节点的所有 ring 由同一个 IO 线程读，它不能阻塞在某一条 ring 上。它只睡在一个地方：节点的反应器，
里面有它的 socket，还有它的唤醒通道——一小页共享内存（"我在睡"的标志），加上一个反应器能等的对象：Linux 上是
`/dev/shm` 里的一个 Unix 数据报 socket（写端发一个字节），Windows 上是一个命名的自动复位事件（写端置位，线程池的
等待把它投递到完成端口）。所以有没有 socket，写端都能立刻叫醒它。读端打开 ring 时把通道的名字写进 ring 头，
写端第一次写入时打开它（只认 `lux_wake_<pid>_<n>_o<启动时间>.<PID 命名空间>` 这种名字，Linux 上它会变成一个路径）。之后每次写入：写端发布槽位 → 内存屏障 → 读"读端是否在睡"；读端：置"我要睡了" → 屏障 → 再看一遍所有 ring → 睡。
两边各写一个字再读对方的字，至少有一方能看到对方，所以不会漏唤醒；读端醒着的时候，写端不做任何系统调用。
写端打不开通道时在 ring 头里记一笔，读端对这条 ring 退回到每 `shm.poll_interval` 轮询一次。

**睡之前先看一会儿：** 读端每次读空就睡，写端就要为几乎每条消息发一次唤醒（一次系统调用），而写端因此变慢，读端更常读空——
一个正反馈，Linux 上一个进程里 8 个接收节点时实测只有约 8 万条/秒（Windows 上一轮更贵、`SetEvent` 更便宜，读端总落后一点，没有这个问题）。
所以读空之后先再看一会儿（`IoThread::spin_`，最长 50 µs）：看到了就加倍，没看到就减半，睡下后 100 µs 内就带着活儿醒来时
从 10 µs 重新开始。消息稀疏时它很快减到零。线程自己那份轮询函数表只在表变了时重新复制，睡前放掉。

### ShmDataPool

- 单独的 SHM 段（默认 64MB），所有订阅者共享读取；同样只有用到的页占内存，释放的块先被复用，所以实际占用接近同时在用的消息总量
- 可变大小的块，每个块头含引用计数和大小。哪些区间空闲只有发布者（唯一的分配方）知道：它自己内存里的两个索引（按偏移、按大小）
- 读端释放最后一个引用时把块压进共享内存里的"已归还"栈（对栈顶 CAS）；发布者分配前一次取走整个栈，把每块并入索引、
  与相邻的空闲区间合并，再取能放下的最小区间、多出的部分切回去。所以大小不一的消息不会把池切碎（原来的单链表只切不合并：
  64 MB 的池切成 1 MB 的块以后，空着也分不出 8 MB；1–3 MB 交替时三分之二的分配失败）
- Ring 中仅存 `PoolDescriptor`（offset + size）；引用计数在块头里，按 offset 找到
- Publisher 分配时自己持有一个引用，每写入一条 ring 就为该读者加一个引用，全部写完后释放自己的；最后一个引用释放时归还
- 分配只有 Publisher 一方（串行）执行，归还可以来自任意进程：归还只是 CAS 压栈，分配方用 exchange 一次取走整个栈，没有 ABA
- 读端拿到的偏移来自别的进程，使用前先校验是否落在池内；每个发布者一个池，订阅端按消息来自哪个发布者选择对应的池

### FrameHeader (48B)

| 偏移 | 字段 | 类型 | 说明 |
|------|------|------|------|
| 0x00 | magic | u32 | `0x4C555846` ("LUXF") |
| 0x04 | version | u16 | 协议版本 (3) |
| 0x06 | flags | u16 | 池 / Ping / Pong |
| 0x08 | topic_hash | u64 | FNV-1a 64-bit 话题名哈希 |
| 0x10 | publisher | u64 | 哪个发布者发的：发布者的 `EndpointId::tag()`，订阅端从发现到的端点算出同一个值 |
| 0x18 | reserved | u64 | 0；留着让负载按 16 字节对齐 |
| 0x20 | payload_size | u32 | 负载大小（不含帧头） |
| 0x24 | sequence | u32 | 该发布者自己的消息编号，每条加一（回绕）；订阅端看到它跳了几个，就知道丢了几条 |
| 0x28 | encoding | u64 | 负载的编码标识（`codec::EncodingId`：格式 + 指纹） |

**Flags 位定义：**
| 位 | 含义 |
|----|------|
| 5 | Pooled（数据在 ShmDataPool 中） |
| 8 | Ping（TCP 心跳请求） |
| 9 | Pong（TCP 心跳响应） |
| 其余 | 0 |

---

## 网络传输详解

### 常量

| 常量 | 值 | 说明 |
|------|---|------|
| `kMaxUdpPayload` | 1472B | 1500 (Ethernet MTU) - 28 (IP+UDP) |
| `kMaxFragPayload` | 1448B | 1472 - 24 (FragHeader) |
| `kMaxFragmentedMsgSize` | 64MB | UDP 分片上限 |
| `kTcpBufferSize` | 2MB | TCP 发送/接收缓冲 |
| `kUdpRecvBufferSize` | 4MB | UDP 接收缓冲 |
| `kFragmentTimeoutMs` | 200ms | 分片重组超时 |

### UDP 路径

- **小消息 (≤ 1424B)：** FrameHeader + Payload 通过 `sendToV()` 散射聚集发送，避免中间拷贝
- **大消息 (> 1424B)：** `UdpTransportWriter` 将消息分片为 ≤ 1448B 的 UDP 包（分片头、帧头和负载分开交给一次聚合发送，不复制负载），接收端 `FragmentAssembler` 重组
- **分片头来自网络，逐项核对后才使用：** 总长度、分片数、分片序号和这一包的实际长度必须互相吻合（按
  `UdpTransportWriter` 的切法），否则计数后丢弃，不为它分配任何内存。重组按"发送者 + 话题 + 组号"区分，
  同一话题上的两个发布者各自从头编号也不会混在一起。未收齐的消息合计最多占 `kMaxPendingFragmentBytes`
  （128 MB），超出时放弃最早的那一条。

### TCP 路径

1. **握手（版本 4）：** 订阅端的节点发起 `HandshakeRequest`（topic_hash, type_hash, 想要的编码, 节点的 `ReceiverId::tag()`，40 字节）→ Publisher 验证并回复 `HandshakeResponse`（接受 / 拒绝原因，12 字节）
2. **数据传输：** FrameHeader + Payload 流式发送
3. **心跳：** Publisher 每 1s 发送 Ping → Subscriber 回复 Pong → 3s 没有任何动静（Pong，或者对方收走了数据）就断开

两端都不为对方等待：

- **连接由订阅端在节点的 IO 线程上分步建立**（`TcpTransportReader::connectAsync()` / `advance()`）。发布者不应答
  （机器不在了，或防火墙把包丢了）时，`createSubscriber()` 和发现线程都不受影响；3 秒内没有结果就放弃这一次，
  0.5 秒后重试，间隔逐次加倍到 8 秒，只要发现服务还认为那个发布者在。连上之后断开的连接同样会重连。
- **发布端的握手由 `TcpTransportWriter::poll()` 在字节到达时完成**，连上来却不说话的对端 3 秒后被丢弃。
- **订阅者收得比发得慢时**（它那条连接的缓冲区满了）：`BestEffort` 的这一帧跳过它，别的订阅者照常收到，
  发布者不等；已经写出一部分的帧，剩下的部分留在连接上随后补发，期间新帧继续跳过它。`Reliable` 等它，
  最多 `max_blocking_time`（默认 5 秒），这么久还没收下这一帧的订阅者被放弃（断开，它会重连，少收的条数它看得到）。
  对端进程死了，内核会立刻断开连接，不用等。
- **帧头声明的长度不被轻信**：超过 `kMaxTcpMsgSize`（1 GB）的直接断开；缓冲区先按 4 MB 预留，其余随数据到达增长。

---

## 平台抽象

| 组件 | Linux / POSIX | Windows |
|------|--------------|---------|
| 共享内存 | `shm_open` + `mmap` | `CreateFileMapping` + `MapViewOfFile` |
| 跨进程通知 / 唤醒 | 注册表：共享内存上的 `futex`；IO 线程：`/dev/shm` 里的 Unix 数据报 socket | 注册表：每个世代一个命名事件；IO 线程：命名的自动复位事件 |
| IO 多路复用 | `epoll` | 只有 IOCP：数据 socket 用零字节重叠读；监听 socket（`WSAEventSelect`）和唤醒事件由线程池的等待投递到完成端口 |
| 套接字 | POSIX sockets | WinSock2（两者共用一份实现，差别只在 `NetSocketOs.hpp`；单播端口独占：Windows 用 `SO_EXCLUSIVEADDRUSE`，只有组播接收用 `SO_REUSEADDR`） |
| 进程身份 | `getpid()` + `/proc/<pid>/stat` 启动时间 | `GetCurrentProcessId()` + `GetProcessTimes` 创建时间 |
| 主机名（只用于提示） | `gethostname()` | `GetComputerNameExA()` |
| 单调时钟 | `clock_gettime(CLOCK_MONOTONIC)` | `QueryPerformanceCounter` |

---

## 性能优化汇总

| 优化 | 机制 | 影响 |
|------|------|------|
| **SmallValueMessage 值传递** | ≤128B trivially-copyable 类型按值传递，跳过 `shared_ptr` | 消除堆分配 + 原子引用计数 |
| **Spin-then-block Executor** | 4096× `_mm_pause` 用户态看门铃，之后在门铃（`LightweightSemaphore`）上睡；生产者每次只做一次原子加，执行器睡着时才有系统调用 | 避免高频场景下的上下文切换 |
| **Intra-only 快速路径** | `has_shm_peers_` / `has_net_peers_` 原子标志 | 纯进程内场景跳过互斥锁 |
| **惰性时间戳** | 仅在 `lifespan > 0` 时调用 `steadyNowNs()` | 消除无条件 syscall |
| **惰性 IoThread** | 首次有事可做时才启动；没有数据时睡眠，由写端唤醒 | 纯进程内节点无多余线程；空闲的跨进程订阅者几乎不占 CPU |
| **发布者私有的遍历计数** | 订阅者列表整体替换；发布者遍历时只增减自己的计数器 | 发布路径无锁，多个发布者之间不争用缓存行 |
| **Lock-free 队列** | `moodycamel::ConcurrentQueue` | O(1) 无锁入队/出队 |
| **SHM 缓存行对齐** | Writer/Reader 各自占一个缓存行 | 减少跨进程 false sharing |
| **散射聚集 I/O** | FrameHeader + Payload 合并为一次 `sendToV()` | 消除中间 memcpy |
| **借用 (Loan)** | 有跨进程订阅者时直接在数据池里构造，否则在堆上构造 | 发布端不做序列化拷贝 |
| **有界 drain** | SeqOrderedExecutor 每次 ≤32 条；其它执行器每轮 ≤1024 条 | 控制重排窗口；过载时不饿死其它订阅者 |
| **按需唤醒** | 写端只在读端睡眠时做系统调用 | 连续发送时没有每条消息一次的内核调用 |

---

## 测试覆盖

| 测试 | 覆盖内容 | 用例数 |
|------|---------|--------|
| `simple_test` | 基本进程内 pub/sub | 基础功能 |
| `node_test` | 域隔离、多节点通信、性能基准（吞吐 / 延迟 / 大消息）、内存泄漏检测 | 12 项 |
| `qos_test` | 两边 QoS 的默认值、keep_last、全留、lifespan、deadline、ContentFilter、Bandwidth、三者组合；`SeqOrderedExecutor` 下的 keep_last / Lifespan 丢弃、超过重排窗口的积压、并发发布；`SeqSet`、`ReorderBuffer` ；比桶还大的消息（以前永远等） | 79 项 |
| `public_headers_test` | 只带公开头文件目录编译：包含 `node/include` 下的每一个头文件（公开头文件一旦依赖私有头文件就编不过），再把节点、发布、订阅、四种执行器、回调组、`spin(node)`、`shutdown()` 用一遍 | 接口 |
| `lifecycle_test` | 运行中拆除，34 组：`stop()` 后不再交付、加入执行器之前发布的消息、执行器运行中从其它线程 / 从自己的回调里 `stop()`（四种执行器）、`stop()` 等待进行中的回调、`removeNode()` 把节点交给另一个执行器、执行器运行中销毁节点、执行器先于节点销毁、订阅者 / 发布者句柄比节点活得久、`Node::stop()` 停掉发布者、另一线程正在发布时销毁节点 / 停止发布者、话题销毁后重建、两个线程同时 `stop()`、句柄与节点在两个线程上同时释放、释放句柄即退订、执行器运行中释放句柄（四种执行器）、回调里释放别的订阅者同时节点换执行器、加入执行器之后创建的回调组、多线程经同一发布者发布时订阅者进出、发布快于处理时 `stop()`（四种执行器）、仍有线程在 `spin()` 时销毁执行器（四种执行器）、`start()` 自带线程与重启（四种执行器）、从回调里停止执行器（含线程池上的回调）、`ScopedNode`、第一个回调就停掉执行器时的 `start()`、订阅者计数（进程内 / 进程间）、回调以引用或指针接收消息 、节点的发布者正为它丢弃消息时销毁执行器（四种执行器；以前会访问已销毁的执行器）、`Domain::shutdown()` 让 `spin(node)` 和执行器的 `spin()` 返回而别的域不受影响、shutdown 之后创建的节点一开始就是停止的并报告 `CreatedAfterShutdown`、在回调里 `shutdown()`、`comm::shutdown()` 作用于所有域（最后一组：不能撤销） | 198 项 |
| `unified_transport_test` | PeerMatching（Reach × 对端位置，按 MachineId 而不是主机名；本机走网络的测试模式；对端网络地址从哪来）、类型标识、自带编码与布局指纹、按选项筛选编码、IoThread、进程内 pub/sub、多 Topic、零拷贝、stop()、emplace、`loan()`、诊断（每种代码有说明和级别、报告带节点与话题、处理函数的替换等调用中的结束、处理函数里的报告不回到它、`WarnOnce` 多线程只报一次、一秒内反复出现只报一次并带上次数） 、IO 线程上的轮询函数增删轮询函数（以前自锁死）、从别的线程移除后它不再运行、FramePool（帧的循环使用、装不下时换大的、在别的线程上读完归还）、太长的话题名（进程内照常、两端各报告一次）、本进程没有订阅者时 `publish(const T&)` 不复制消息 、MessageCache（对象的复用、上限、对象比持有者活得久）| 120 项 |
| `encoding_test` | 两个进程之间用哪种编码，8 个场景（用测试里注册的两种玩具格式）：订阅者只接受其中一种、没有共同编码时不连接、一个发布者两种订阅者、跨机时发布者注册的顺序决定、TCP 每条连接一种编码、结构体布局不同时退到注册的格式、同机用自带字节而跨机用注册的格式、借出的消息到两种订阅者 | 端到端 |
| `readme_examples_test` | README.md 的主要示例（最小示例、回调组、多传感器融合、自己的格式、收到信号时退出）照原样编译并运行，只带公开头文件目录 | 4 项 |
| `seq_order_test` | 两个订阅者交替编号的 40 万条积压，一次 `spinSome()` 全部按序交付且不出重排环；10M 消息全序验证 + 重排缓冲统计 | 2 项 |
| `seq_order_wakeup_test` | `SeqOrderedExecutor::spinSome()` 的漏唤醒压力测试：生产者只在拿到名额时发布、回调归还名额，执行器一旦漏掉一条已交付的消息流水线就停住，由看门狗判失败 | 200 万条 |
| `executor_feature_test` | 跨执行器、启停、`spinSome()` 与 `spin()` 交付一致、回调组混用、链式转发、空队列 `spinSome()`、多节点共用执行器、四种执行器的交付、回调里 `stop()`、执行器快要睡下时到达的消息、`EventCount`、`Gate`、`spinOnce()`、`spin()` 开始之前的 `stop()`（四种执行器）、同一时刻一个线程（另一线程的 `spinSome()` / `spinOnce()`、回调里调用自己的执行器）、发布快于处理时 `spinSome()` / `spinOnce()` 照样返回、其它订阅者和 `removeNode()` 照样得到服务 、两个执行器的回调同时向对方要求移除节点（以前互相等死）、多线程执行器一次就绪的订阅者多于线程池队列、工作线程在等它（以前死锁）、`spin(node)` 两个线程各转各的且 `node.stop()` 让它返回、`spinOnce()` 一个回调 / `spinSome()` 调用时就绪的 / `spinAll()` 直到没有（四种执行器）、多线程执行器互斥组之间并行而组内串行、Reentrant 同一订阅者并行、200 次 `spin(node)` 后 `node.stop()`（以前释放后使用） | 114 项 |
| `timeorder_executor_test` | 多传感器时间排序（各重排窗口下均有消息交付且无乱序）；消息自己的时间（`TimedMessage`：自己的 `lux_message_time`、成员的、内置的，编译时检查；自己的时间乱序发出、按时间交付；后面没有消息也按时交付；运行中把 offset 改成 0；一小时之后的时间不冲掉别的；比已交付的还早的被丢弃并计数；自己的时钟、时钟往回走） | 功能验证 |
| `discovery_test` | ShmRegistry（含 touch / snapshot、槽位归属校验、按进程存活回收、最后一个使用者离开时移除段名、容量不一致时拒绝）、DiscoveryService 事件（Discovered / Updated / Lost）、`waitForChange` 唤醒、回调里增删监听者和端点 / 慢回调不挡别人 / 移除后不再被调用、撤销之后晚到的心跳和公告不把端点带回来 | 发现流程 |
| `shm_transport_test` | Ring 读写、RAII ReadView、工厂函数的错误返回、DataPool 操作、已死进程遗留段的回收（进程号被复用的也回收，别的 PID 命名空间的不动）；ring 里剩下的由读端还是写端归还只有一方能定（含两边同时动手 2000 轮）；段按它实际的大小一次映射、头部声称的大小超过段本身时拒绝；一个线程反复创建和撤掉 ring / 数据池、另一个线程同时去打开，结果只能是"打开了 / 不存在 / 还没建好"；同名 ring 重建后旧读端看到关闭、旧写端不碰新 ring；几何不可能的头部被拒绝；比共享内存还大的 ring 建不起来（不是写入时崩溃） | 传输层 |
| `cross_process_shm_test` | 多进程 SHM 发布/订阅，25 个场景：启动顺序、多订阅进程的加入与退出、消息类型不一致、同进程多订阅者 / 多发布者、顺序执行器晚加入、超过槽位的大消息、多发布进程的数据池、注册被回收后重新登记、`loan()`、进程被挂起 7 秒、另一线程正在向其它进程发送时销毁发布者的节点；Reliable 全速发 10 万条一条不少；4 槽 ring 上 BestEffort 丢的条数被 `lostMessageCount()` 一条不差地数到；订阅进程被杀后 Reliable 发布者不卡、它占的数据池块被还回来；订阅进程被冻结时发布者只等一次 `max_blocking_time`，之后跳过它，它解冻后数出自己少收了多少（冻结两次：每次各等一次、各报告一次 `SubscriberStalled`）；订阅者在 Reliable 全速发送中退订（进程还在），发布者不为它等；订阅者在发布者不发消息时退订，它的 ring 立刻关掉（同名 ring 不会被晚到的关闭删掉）；进程还在的订阅者退订后，它没读的数据池块被还回来；两个线程同时发布，订阅端不报假的丢失；同一节点的 5 个订阅者共用一条 ring（各自的过滤、历史深度，中途走一个、来一个，全部走了又马上来一个）；接收中的节点里订阅者反复进出（有的在自己回调里停止），节点在消息流中被销毁；同节点 3 个订阅者收大于 4 KB 的消息只解码一次 | 端到端 |
| `net_path_test` | 多进程网络通路（本机回环），13 个场景：UDP 小消息、TCP 大消息、Reliable、发布进程退出后换一个、订阅者在另一个进程、连接被重置（RST）后重连、Reliable 等冻结的订阅者时 stop() 立刻返回、两个冻结的订阅者只等一次 max_blocking_time、等待期间新订阅者照样被发现、没有 UDP 套接字的订阅者收到 TCP 上的大消息、乱序的数据报不算丢失而真缺的 50 ms 后才算（且只增不减）、另一进程一个节点里 3 个订阅者共用数据报和 TCP 连接、从未被发现的发布者（数据报照常交付和计数，静默 10 秒后为它留的通道丢弃） | 端到端 |
| `net_transport_test` | UDP/TCP 发送接收（含放不下的数据报整个丢弃、端口独占与共享、对方关闭）、分片重组（含对不上的分片头、两个发送者同组号、未收齐消息的内存上限、超限时让位的是占用最多的话题）、不应答的监听端、超长帧头、Reliable 发送等待时照样接受新连接并完成握手、interrupt() 立刻结束等待、同一接收节点的第二条连接替换第一条 | 395 项 |
| `loopback_optimization_test` | ring 的 closed 标志与长度上限、DataPool 分配 / 引用计数 / 越界偏移拒绝、4 GB 之外的池偏移、归还的块合并（不碎片化）、别的线程归还与分配同时进行 |  80 项 |

仓库里 `node` 之外的测试：

| 测试 | 覆盖内容 | 用例数 |
|------|---------|--------|
| `native_test`（`builtin_msgs/`） | 内置消息以自带字节传递：哪些结构体按内存原样拷贝、哪些逐字段写；名字与指纹；全部消息往返；截断、过长、长度不可能的字节被拒绝；指纹的数值本身 | 129 项 |
| `codec/` 下的测试 | 编码接口与注册表、各格式对每条内置消息的往返、自定义消息的生成、真实消息经各格式在进程间传递，见 [`codec/README.md`](../codec/README.md) | — |

---

## 已知不完善之处

### 功能缺失与未验证

1. **跨机器通路只在一个网段、三台设备上验证过**
   - *现状：* Windows（MSVC）和 Linux（GCC）两台机器经 Wi-Fi 双向收发，小消息、Reliable、256 KB 到 8 MB 的大消息均无缺失、无乱序、无损坏。
     加上一台安卓手机的网格测试（每台 2 个进程、每个进程 2–3 个节点、每个节点在三个话题上既发又收，60 秒）：768 组（订阅者，话题，来源）
     全部正确，可靠话题从第 0 条完整收到最后一条；各杀一个进程、各迟到一个进程也通过。
     没有做长时间运行，没有在多网卡机器上验证多播走哪块网卡（默认交给系统，`NodeOptions::network.local_address` 可以指定一块），也没有跨路由器（多播默认出不了网段）。
   - *另外：* UDP 通路没有重传，丢了就是丢了（Wi-Fi 上三台设备同时收发时，跨机器的 BestEffort 送达 97%–99.2%；丢的集中在一台机器
     同一时刻向很多远端订阅者发出的包，最多 8.6%，不是发送套接字溢出；少收的条数订阅者看得到，见 `lostMessageCount()`）；
     需要不丢的话用 Reliable（全部走 TCP）。

2. **完整验证过的只有 x86-64 上的 Windows 和 Linux**
   - *现状：* Linux 上用 GCC 16 构建，全部测试通过，并在 ThreadSanitizer、AddressSanitizer + UBSan 下跑过一遍。ThreadSanitizer 要带上 `TSAN_OPTIONS=suppressions=node/test/tsan.supp`：它屏蔽 moodycamel 队列里两种不是竞争的报告（同一队列多个消费者时它用的独立 acquire 栅栏 GCC 的 TSan 不认；线程退出钩子读的一个 relaxed 标志），文件里写了原因。macOS / BSD 不支持（非 Windows 分支直接使用 futex、epoll、eventfd）。
   - *ARM（Android，2026-11-29）：* 用 NDK r30 交叉编译，在一台骁龙 870 的手机（Android 13）上运行。进程内的 13 个测试程序全部通过，进程内吞吐与 x86 同一量级。反复运行时 `SeqOrderedExecutor` 的两项测试曾偶发失败（`qos_test` 20 次 1 次，`lifecycle_test` 20 次 3 次；Linux x86 上 100 次 / 30 次 0 次），查明都不是内存序问题，而是手机更慢：一项是测试里寿命只有 1 毫秒的消息在执行器被唤醒前过期（手机上从睡眠中唤醒执行器、交付一条消息，p99 约 1 毫秒，最长 5.6 毫秒），已改测试；另一项是 `stop()` 丢弃上千万条积压时归还序号太慢（2–8 秒，偶尔超过测试的 10 秒上限），归还的序号改存成分页位图之后，手机上丢弃 800 万–1900 万条用 0.5–1.2 秒。之后反复运行 205 次，0 失败。
   - *Android 上同机的进程之间走网络：* 共享内存是空实现，发现服务在这种平台上只跑多播，每个进程自己就是一台“机器”（见“端点身份”）：
     `Reach::Network` 的节点和同一台设备上的其它进程、和其它机器一样经 UDP / TCP 通信（进程里打印一次说明）；`Reach::Machine` 的节点退回进程内。
     同一台手机上两个进程、各两个节点的网格测试（2026-11-30）：48 组全部正确，BestEffort 送达 100%。
     测网络通路的测试（`net_path_test`，以及 `encoding_test`、`message_transport_test` 里走网络的场景）在手机上也通过：没有注册表，进程之间经回环网卡上的多播发现彼此。
     需要同机共享内存的测试和场景在手机上仍然不通。
   - *Android 息屏时发现不了别人：* 没有应用持有 `WifiManager.MulticastLock` 时，Wi-Fi 在息屏打盹时过滤收到的多播；手机发出的多播别人照样收得到。
     亮屏时测试的那台手机（Redmi K40，Android 13）放行。已经建立的连接息屏后照常工作。

3. **节点有 socket 时，共享内存的接收曾经不是唤醒式的（已改，2026-11-30）**
   - 原来 `Reach::Network` 节点的 IO 线程睡在 socket 上，另一个进程叫不醒它，每 1 ms 看一遍 ring。现在唤醒通道是反应器等待的对象之一（见"唤醒"）：
     同一台 Linux 机器上 64 字节 1 kHz 往返，`Reach::Network` 与 `Reach::Machine` 的中位数都是约 166 µs（p99 约 185 µs）；
     空闲的联网订阅进程每秒醒约 16 次（发现服务和分片清理的定时事务），原来它的 IO 线程每秒醒约 1000 次。

4. **订阅进程崩溃时，有一条数据池引用收不回来**
   - *现状：* 订阅进程崩溃后，发布者在等它的 ring 或数据池时、或发现服务报告它离开时，查到它的进程已经不在，就把它 ring 里还没读的引用还回去。
     进程还在、只是退订的订阅者在 ring 头里标明"读端走了"，发布者放下这条 ring 时归还它没读的引用（2026-12-01）。
     "读端走了 → 读端又回来"和"读端走了 → 发布者收回"由同一个字上的 CAS 决出先后，所以剩下的引用只会被一方归还（2026-12-04；
     原来节点恰在发布者放下 ring 的那一刻重新订阅时，两边可能各还一次）。
     收不回来的只剩崩溃那一刻它已经从 ring 取出、还没还的那一条。
     另外，被杀的进程自己创建的 ring 和数据池留在共享内存里（Linux 的 `/dev/shm`），要到下一个使用这个库的进程启动时才被回收
     （占的只是写到过的页）。每个段的名字说明是谁建的（进程号、进程的启动时间、PID 命名空间）：进程号被别的程序复用了也认得出原主已死；
     别的 PID 命名空间（共享 `/dev/shm` 的容器）建的段一律不动，因为从这边看不见那个进程是死是活（2026-12-04）。

5. **压缩和加密支持**
   - *现状：* 没有实现；帧头里也没有为它们留标志位（`flags` 只有 Pooled / Ping / Pong）
   - *改进方向：* 实现 LZ4/zstd 压缩 + TLS/AES 加密

### QoS 执行完整度

| QoS 特性 | 状态 | 说明 |
|----------|------|------|
| keep_last | ✅ 完整实现 | 入队时裁剪 |
| Lifespan | ✅ 完整实现 | 出队时过滤；从本地入队时刻起算（所有通路一致） |
| ContentFilter | ✅ 完整实现 | 入队前过滤 |
| Bandwidth Limit | ✅ 完整实现 | TokenBucket 限流 |
| Deadline 监控 | ⚠️ 基础实现 | 回调可触发，但仅在 IoThread 运行时有效 |
| Reliability | ⚠️ 部分实现 | SHM：读端进程在就等空位（最长 `max_blocking_time`），进程没了立刻放开；Net：TCP；没有端到端 ACK/重传，少收的条数订阅者看得到（`lostMessageCount()`） |

### 性能基准 (参考)

测试环境：Windows 11，MSVC 2022，RelWithDebInfo，moodycamel::ConcurrentQueue；2026-11-28 实测。各项为 3 次运行的中位数，
同一项的各次之间相差可达 20%–40%，只宜看量级和趋势。

**进程内**（`executor_benchmark_test`，每项 500 万条小消息）

| 场景 | 吞吐 (M msg/s) |
|------|------|
| SingleThreaded `spin()`，1 发布者 1 订阅者 | 7.3 |
| SingleThreaded `spinSome()` | 10.2 |
| MultiThreaded（4 线程），互斥组 | 7.6 |
| MultiThreaded（4 线程），可重入组 4 订阅者（按交付数计） | 12.9 |
| SeqOrdered `spinSome()`，2 发布者 2 订阅者 | 12.4 |
| TimeOrdered `spin()`，offset=0 | 6.4 |
| 1 发布者 → 16 订阅者（按交付数计） | 20.4 |
| 1 / 2 / 4 / 8 个发布者 → 1 个订阅者 | 10.0 / 9.4 / 10.7 / 11.2 |

同一组测试在 Linux 上（Manjaro、GCC 16、12 核，2026-11-29，12 次运行的中位数）：

| 场景 | 吞吐 (M msg/s) |
|------|------|
| SingleThreaded `spin()` / `spinSome()` | 7.8 / 7.4 |
| MultiThreaded（4 线程），互斥组 / 可重入组 4 订阅者 | 6.6 / 15.5 |
| SeqOrdered `spinSome()`，2 发布者 2 订阅者 | 11.7 |
| TimeOrdered `spin()`，offset=0 | 6.4（约六成的运行在 6 左右，其余在 8–10） |
| 1 发布者 → 16 订阅者（按交付数计） | 21.5 |
| 1 / 2 / 4 / 8 个发布者 → 1 个订阅者 | 7.1 / 8.3 / 8.9 / 11.7 |

上面 Windows 那张表是在一台笔记本上测的（大小核，且有后台负载），同一份代码隔几个小时重测可以低 25%–40%；
要比较两个版本，请在同一台空闲机器上交替运行两者。

**同机器跨进程**（`shm_benchmark_test`，共享内存）

| 场景 | 结果 |
|------|------|
| 单条延迟（1 kHz，`publish()` 到回调） | 中位数约 70 µs，p99 约 200 µs，偶有几毫秒的个例 |
| 64 字节消息连续发送（Reliable） | 约 2.7 M msg/s |
| 1 MB 消息连续发送（Reliable，经数据池） | 约 2200 msg/s（约 2.1 GB/s） |
| 订阅进程空闲时的 CPU 占用 | 约 0.03% 的一个核 |

同一节点的多个订阅者共用一条通道（2026-12-02，`shm_benchmark_test`，Reliable 全速；每个订阅者的速率 / 订阅进程每条消息的 CPU；
"8 个节点"是每个订阅者一条 ring，即共用之前的代价；各两遍）

| 订阅者 | Windows 64 B | Windows 1 MB | Linux 64 B | Linux 1 MB |
|------|------|------|------|------|
| 1 个 | 4.3–4.8 M/s，0.42 µs | 3000–3200/s，520–570 µs | 5.8 M/s，0.35 µs | 9900/s，205 µs |
| 8 个，同一节点 | 1.5–1.7 M/s，1.0–1.15 µs | 2750–2900/s，600–620 µs | 1.15 M/s，1.3 µs | 7600–9800/s，205–257 µs |
| 8 个，8 个节点 | 1.3–1.5 M/s，5.6–6.2 µs | 1100–1400/s，5.9–7.3 ms | 80 k/s，70–78 µs | 3000–5200/s，1.4–2.6 ms |

同一节点的 8 个订阅者，1 MB 消息只读一次、共用一个对象，速率和 CPU 与 1 个订阅者几乎一样；64 字节消息的每条成本主要是
8 次回调（一个单线程执行器）。

**压力测试**（2026-11-29；Linux：Manjaro、GCC 16、12 核；Windows：同上一节的机器；两台机器之间是 Wi-Fi。每项只跑了
一遍、每遍 3–6 秒，只宜看量级）

同机器跨进程（共享内存，Linux）

| 场景 | 结果 |
|------|------|
| 64 字节定长消息，全速，BestEffort / Reliable | 约 5.3 / 5.3 M msg/s，丢 0.3% / 不丢（2026-12-01，4 遍的中位数） |
| 64 字节定长消息，10 万–200 万条/秒匀速 | 单程延迟中位数 1–3 µs，p99 约 5 µs |
| 64 字节，1 kHz 往返（发 → 回 → 收） | 中位数约 160 µs（Windows 上约 90 µs）：四次线程唤醒 |
| 1 MB，全速 | 约 12 600 msg/s（约 12 GB/s） |
| 8 MB，全速，默认 64 MB 数据池 | 发 1250 帧/秒，33% 因池满被丢 |
| 32 MB，全速，512 MB 数据池 | 约 120 帧/秒（约 4 GB/s），单程约 14 ms，不丢 |

网络通路（Linux 上两个网络隔离的容器之间，链路本身不是限制）

| 场景 | 结果 |
|------|------|
| 64 字节，全速，UDP / Reliable（TCP） | 约 27 万 / 25 万 msg/s，不丢 |
| 16 KB（UDP 分片），全速 | 约 2.2 万 msg/s（约 350 MB/s），不丢 |
| 1 MB / 8 MB / 32 MB，全速，Reliable | 3.7 / 2.6 / 2.1 GB/s（3700 / 320 / 66 帧每秒），不丢 |
| 256 KB，全速，BestEffort | 订阅端收到约 1.56 万帧/秒，其余被跳过，不断连 |
| 64 字节，1 kHz 往返，UDP / TCP | 中位数约 170–180 µs，p99 约 200 µs |

两台机器之间（Wi-Fi，Linux 发、Windows 收）

| 场景 | 结果 |
|------|------|
| 64 字节，1 kHz / 10 kHz，UDP | 不丢 |
| 64 字节，全速，UDP / Reliable（TCP） | 约 8.3 万 / 49 万 msg/s，不丢 |
| 1 MB / 8 MB，全速，Reliable，各 15 秒 | 约 53 MB/s（53 / 7 帧每秒），与同方向不经过库的裸 TCP 实测（53 MB/s）相同 |
| 64 字节，200 Hz 往返 | 中位数 10–16 ms（同一时刻 ICMP 往返平均 9 ms） |

这条链路两端都是无线：协商速率 1733 / 2402 Mbps，但每个字节要经路由器在同一信道上转发一次，实测裸 TCP 只有
440–540 Mbps。库在这条链路上跑满了它；链路不是限制时库自己的上限见上一张表（8 MB 帧约 2.6 GB/s）。

**消息编码的开销**（结构体自带的字节与各种线上格式的对比：线上大小、编解码耗时、内存、端到端延迟和吞吐）在 [`codec/README.md`](../codec/README.md)。结论：同一台机器上用结构体自带的字节（默认如此，不需要任何格式库），跨机器再按需要选格式。

**规模上的瓶颈**（由上面的测试和"机器人集群"模拟得出：每个机器人一个节点，一个共享话题、一个自己的话题，各发各收）

1. **同机每个发布者到每个接收节点（每种编码）一条 ring，各占一个句柄**（2026-12-02 之前是每一对发布者和订阅者一条）。 ring 默认 16 个 1 MB 的槽位，但段创建时不再写满
   （2026-11-30 之前整条清零，两个进程各 12 个机器人时每个进程常驻 2.4 GB），实际占内存的只是写到过的页：
   小消息每条 ring 约 64 KB；两个进程各 3 个节点、三个话题的网格每个进程常驻 12.6 MB（以前 671 MB）。
   现在先碰到的是句柄上限（默认 1024）：两个进程各 12 个机器人时句柄 472 个。
2. **一条 ring 默认只装得下 16 条消息**，与消息大小无关。发布快于读取时 BestEffort 直接丢，Reliable 等待。
3. **网络端点的创建曾阻塞约 100 ms（已改）。** 公告包重复发 3 次、间隔 50 ms，原来在调用者线程上同步做：
   每容器 32 个机器人（128 个端点）启动用了 13 秒。现在第一遍当场发，后两遍由发现服务的线程补发，
   3 个节点 18 个端点的创建由 1.8 秒变为 4 毫秒；销毁本来就快（13 毫秒）。
4. **每个网络发布者到每个接收节点（每种编码）一条 TCP 连接**（2026-12-02 之前是每一对发布者和订阅者），不管它们之间是否有大消息。每容器 32 个机器人时每个进程
   3300 个句柄。
5. **小消息在网络上一条一个系统调用、一个数据包**，而且是对每个接收节点各发一次（单播；2026-12-02 之前是每个订阅者）。所以单个发布者对单个
   订阅者的上限约 27 万条/秒，订阅者越多越低；在真实链路上 TCP 因为会合并小帧反而比 UDP 快 6 倍。
6. **大消息每一帧被拷贝两次以上。** 共享内存：发布时拷进数据池，订阅时再拷出来（借用接口 `loan()` 能省掉前一次）。
   TCP：序列化一次，内核收发各一次，读端每次只读 8 KB 再拼接，反序列化再一次。
7. **低频率时延迟由线程唤醒决定。** 一条消息到回调要唤醒两个线程（节点的 IO 线程，再到执行器线程）。
8. **执行器在等消息时先自旋 4096 次。** 中等频率下（几千到几万条/秒）它基本不睡，占满一个核。
9. **订阅者默认不限队列长度（`keep_last = 0`）。** 处理不过来时积压和延迟一起无限增长；全速 64 字节带堆分配的消息时，
   单程延迟到了 0.5–1 秒。面向控制的话题应设 `keep_last`。（带堆分配成员如 `std::vector` 的 64 字节消息，2026-12-01 起
   由执行器线程解码，全速时订阅端约 4.4 M msg/s；在这之前 IO 线程分配、执行器线程释放，glibc 下两个线程争用分配器的锁，
   约 1.4 M msg/s 就积压。有内容过滤的订阅者、大于 4 KB 的消息仍在 IO 线程上解码。）
10. **每个域每台机器最多 1024 个端点**（注册表容量），发现包每个端点每 2 秒一个 392 字节的多播包。
