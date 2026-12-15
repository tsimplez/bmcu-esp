# 项目简介 (团子 BMCU-ESP)
致力于统一 BMCU 固件(针对EPS32系列)
- 全io可配置
- 项目切换(允许有多个不同pcb)
- 支持多种挤出机 tt电机 n20电机 电磁离合 以及 370电机
- 模块的自由扩展

非常欢迎大家来根据本项目做出独属于自己的 BMCU

- [交流群 1093447641 欢迎加入](https://qm.qq.com/q/hrK8NNwo6Y)
- [BOM清单 https://b.242499.xyz/bmcu](https://b.242499.xyz/bmcu)
- [pcb https://oshwhub.com/tz_simple/project_vsifmgrt](https://oshwhub.com/tz_simple/project_vsifmgrt)
- [挤出机模型地址 https://makerworld.com.cn/zh/models/3120969](https://makerworld.com.cn/zh/models/3120969)

团子 BMCU 是一套面向 3D 打印机的自动材料更换控制单元固件，实现了与 Bambu Lab 打印机的 BambuBus 通信协议

> 本固件基于社区逆向工程实现，与 Bambu Lab 官方无关，仅供学习研究，非官方支持版本

## 烧录教程

| 板型 | ESPHome Web 首次烧录 | BMCU 网页 OTA 更新 |
| --- | --- | --- |
| ESP32-S3（16 MB Flash、OPI PSRAM） | `esp32s3-*.factory.bin` | `esp32s3-*.bin` |
| 合宙 ESP32-C3 经典款 / 简约款 | `esp32c3_air-*.factory.bin` | `esp32c3_air-*.bin` |

ESPHome Web 手动选文件时会擦除 Flash 并从 `0x0` 写入；普通 `.bin` 只包含应用，不能用于这个烧录入口。已能正常启动且需要保留设置时，请使用 BMCU 网页 OTA

1. 在 [Releases](https://github.com/tsimplez/bmcu-esp/releases) 下载对应板型的 `.factory.bin` 完整镜像
2. 电脑使用typec连接好esp32
3. 打开 [在线烧录网站](https://web.esphome.io)
4. 点击连接 -> 左上角选择串行端口 -> 点击安装（在 准备首次使用 旁边） -> 选择下载好的固件安装就可以了
5. 最后连接esp32 的 wifi（BMCU_xxxxxx）访问 [192.168.4.1](http://192.168.4.1) 或 [http://bmcu.local](http://bmcu.local)

在 Web 管理页的「配网」中可切换「WiFi 指示灯」。关闭后，配网、连接和重连期间均保持熄灯。设置立即生效，重启或忘记网络后保留。旧配置默认开启，恢复出厂设置后重新开启

ESP32 连接路由器时默认启用 IPv4 和 IPv6 双栈，配网热点仍使用 `192.168.4.1`。配网成功仍以获取 IPv4 地址为准，无需等待 IPv6。路由器提供 IPv6 自动配置时，可在「运行状态」点击 IPv6 地址打开管理页，也可在浏览器输入 `http://[2001:db8::1234]/`（替换为设备实际地址，保留方括号）。链路本地地址需要指定访问端网卡，页面仅显示该地址

## 和打印机连接
BMCU先不和打印机连接, 先设置打印机
1. AMS类型切换 AMS/AMS 2 Pro/AMS HT
2. A1版本需要 01.07.02.00 

(不然就第一次有效，后续打印会失败(具体可以看这个 https://github.com/jarczakpawel/BMCU-C-PJARCZAK/blob/main/bmcu-vs-firmware-locks.md))
3. 都准备好后接线, 接线为【A - A】【B - B】【GND - GND】【24v - 24v】(这个24v可以不要，用数据线供电就行)

拓竹A1打印机端 4P接口线序

<img src="png/ams2.png" alt="ams2.png" height="160"> <img src="png/ams1.png" alt="ams1.png" height="160">

## 扩展说明
缓冲 就是 挤出机那个弹簧(有两个的或者一个弹簧的) 目的 给管道增加压力  减少打印机拉耗材的阻力

- 进料微动（每个通道一个，实现自吸(辅助进料)和耗材在线检测）
- 缓冲微动【主动缓冲,主动给管道增加压力】（设置在各电机处）辅助送料，减轻打印机压力(阻力变小，打印机更轻松的拉动耗材)并减少空打情况(实现有两种方式【霍尔】【微动】)
- 五通缓冲微动【被动缓冲,只有在五通被拉下才启动电机】（和缓冲微动一样的原理，但是只有一个）打印机进料会导致五通下压，下压会触发微动开关并短暂启动电

可在网页选择「压下补料一次」（默认）或「压住间歇补料」。两种方式共用进料时长；间歇模式在电机停下后等待设定的间隔，仍压着才启动下一轮，松开不打断已启动的一轮

[适配机械键盘按键轴体 模型地址 https://makerworld.com.cn/zh/models/1911184-huan-chong-wei-dong-gua-pei-ji-jie-jian-pan-an-jia](https://makerworld.com.cn/zh/models/1911184-huan-chong-wei-dong-gua-pei-ji-jie-jian-pan-an-jia)

[适配K12微动-21x6.4mm 模型地址 https://makerworld.com.cn/zh/models/1911156-huan-chong-wei-dong-gua-pei-k12wei-dong-21x6-4mm](https://makerworld.com.cn/zh/models/1911156-huan-chong-wei-dong-gua-pei-k12wei-dong-21x6-4mm)

- 单霍尔（需要搭配 home assistant (不然没办法知道当前阶段是否在打印)）（本项目独有）

需要把 离线 切换回 在线或者自动（功能使用电机堵转实现（打印机会退料在进料（只能直接离线）有概率提示堵转））

## 方案

### 最低成本（杜邦线计划）（无io扩展模块，4色（最低24元）或者8色）
*** 必须 ***
- esp32（合宙esp32c3）
- tt电机（1/48黑头单轴）
- ttl转485模块（TX和RX最好，有DE也可以用就是了）
- drv8833电机驱动（黑版最好）
- 杜邦线

--- 可选 ---
- pcb版（没有画，用杜邦线连接吧）
- 微动（三脚带柄13.5mm按键微动）
- 弹簧外径5*长度10*线径0.4
- M3*20沉头螺丝
- M3*5沉头螺丝
- AMS数据线（4pin公对公，原厂线序，不是延长线）
- MX3 2*2 弯针座

### 团子pcb板子（最大支持16色）
*** 必须 ***
- esp32（合宙esp32c3）
- tt电机（1/48黑头单轴）
- ttl转485模块（TX和RX最好，有DE也可以用就是了）
- drv8833电机驱动（黑版最好）
- 杜邦线

--- 可选 ---
- [嘉立创pcb版 https://oshwhub.com/tz_simple/project_vsifmgrt](https://oshwhub.com/tz_simple/project_vsifmgrt)
- 微动（三脚带柄13.5mm按键微动）
- PCF8575 (io扩展模块)
- AMS数据线（4pin公对公，原厂线序，不是延长线）
- MX3 2*2 弯针座
- 弹簧外径5*长度10*线径0.4
- M3*20沉头螺丝
- M3*5沉头螺丝

### 大板电磁离合八色（Ultimate Pico RP2040，PCB2）

在仓库根目录执行 `pio run -e pico_clutch_8`，生成 `.pio/build/pico_clutch_8/firmware.uf2`

- Pico 通过编译环境选择默认项目，`pico_clutch_8` 使用 `pico-clutch-8` 预设，原 `pico` 环境保留独立电机接线，Pico 没有网页配置入口
- **复用旧模块时请先核对接线**，空白设置区首次启动会保存本预设，已有有效设置仍优先加载，刷入新固件不会自动把旧接线改为离合模式
- 两个 AMS 共八路，按 PCB 的「电磁1」至「电磁8」编号，共用一台电机，每次只吸合一路，吸合和释放各等待 100 ms
- 在 `src/project_presets.h` 的 `PICO_CLUTCH_8.pins` 中逐路设置 `pullback_timeout_s`，范围 3～30 秒，八路均默认 7 秒，从共享电机启动时计时，离合等待时间另算
- 退料超时在首次初始化和恢复默认时采用预设值，某路超时越界时只回退该路，重新编译和烧录会保留 Flash 中已保存的有效值
- RS485 使用模式 2，TX 接 GP0，RX 接 GP1，RE 和 DE 共接 GP2
- 烧录后用 USB 数据线连接主控，打开对应的 USB 虚拟串口（115200）查看主板日志，串口未打开或发送缓冲区已满时可能丢失部分输出，启动日志不会补发
- 共享电机进料接 GP4（M+ / AIN1），退料接 GP5（M- / AIN2），I2C1 扩展口使用 GP6（SDA）和 GP7（SCL）
- 八路离合和进料微动均直连主控，不依赖 PCF8575，五通总微动、缓冲微动和霍尔默认留空

| 电磁接口 | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 离合控制（高电平吸合） | GP8 | GP9 | GP10 | GP11 | GP12 | GP13 | GP14 | GP15 |
| 进料微动（低电平触发） | GP26 | GP22 | GP21 | GP20 | GP19 | GP18 | GP17 | GP16 |

首次使用前请核对电机实际进退方向、离合吸合电平和微动触发电平，尤其注意第 1 路微动单独接 GP26

## 关于 BMCU
### 通信方式说明
1. 485(和官方AMS一样),方便(推荐)
2. mqtt(局域网通信),不限制打印机版本和机型.不过这样手机就不能发起打印了

### 工作方式说明
- 没离合的挤出机 打印中 电机必须启动（耗电，电机容易坏）
- 有离合的挤出机 可以在打印中 电机不启动,阻力会大一点。可以通过 五通微动 缓存 让打印中电机也启动，助力减小

### 功能说明
- 微动 进料的第一个微动（实现自吸和耗材在线检测） 第二个微动（实现最大退料距离）
- 霍尔
一般都是用来实现缓冲功能（可以减少对打印头的压力，打印机拉耗材更轻松）
也可以用来实现耗材空打和检测（本项目就是）

## 关于挤出机
### tt挤出机模型
以下两种方案来自群内大佬【Ethan QQ: 12204597】
- 【tup】可用【压脉带(医院打针前 绑大手臂那个)】替换 规格【内径4，外径8】
- 齿轮可以用【滚花螺母(中间接触耗材处需要打磨一下)】替换 规格【m6 6~12 10】

### 进料问题
- [到五通不进料  https://b23.tv/3ujCycz](https://b23.tv/3ujCycz)
- 离合型tt挤出力比较小

## BOM清单
也可以看这个清单 https://b.242499.xyz/bmcu
### 必须
| 品名 | 参考图  | 数量 | 说明 |
|---|---|---|---|
| esp32 | <img src="png/esp32c3.jpeg" alt="esp32c3" height="160">  | 1 | 简约 和 经典 都可以 |
| RS485模块 TTL转RS485 | <img src="png/485.png" alt="485" height="160"> <img src="png/485de.png" alt="485de" height="160"> | 1 | 两种都可以 |
| PCF8575 | <img src="png/PCF8575.png" alt="PCF8575" height="160">| 2 | 一个就是4色 两个就是8色 3个12色 4个16色 |
| DRV8833电机驱动 | <img src="png/DRV8833.png" alt="DRV8833" height="160">| 4 | 一个控制两个电机 |
| TT电机 1/48黑头单轴 | <img src="png/tt.png" alt="tt电机" height="160">| 8 | 白头应该也可以 几色就几个 |
| 压板弹簧外径5*长度10*线径0.4 |  | 8 | 无所谓，长了就剪 |
| M3沉头螺丝 |  | * | 推荐每个规格都买(平时也用的到) 一种的话推荐(M3*20 长了就剪) |

### 可选
| 品名 | 参考图  | 数量 | 说明 |
|---|---|---|---|
| 三脚带柄13.5mm按键微动 | <img src="png/wd.png" alt="wd" height="160"> | 8 | 可以不要 功能(可自吸和耗材在线检测) 至少一个电机一个|
| AMS数据线（4pin公对公，原厂线序，不是延长线） | <img src="png/ams.png" alt="线" height="160">| 1 | 杜邦线也不是不能用 打印机ams接口是(上左 B 上右 A 下左 GND 下右 24V)和485模块的关系是(A接A B接B) |
| MX3 2*2 弯针座 | <img src="png/amsm.png" alt="amsm" height="160"> | 1 | AMS数据线接口 |
| mini 5V电源模块 | <img src="png/dy.png" alt="电源" height="160">| 1 | 不用也可以 用手机数据线(type-c)接esp32 |
| 2.54排母，要4P 5P 6P 10P 16P 可以直接买一份1x40P的自己剪断 | <img src="png/pm.png" alt="pm" height="160">  | * | 不要也可以 直接焊接到pcb上(不方便拆) 买2P和3P组合使用也可以|
| xh2.54直针插座| <img src="png/xh.png" alt="xh" height="160"> | * | 一个电机一个 |
| 温湿度模块|  | * | 可选|

### 模块使用说明
#### 关于 485 模块
成功和打印机连接后, 显示【固件与打印机不匹配】是正常的

- 有点容易坏
- a b gnd(地)可以随便接,只要24v线不要搞错就可以
- 正常情况是两个灯一起闪烁

##### 就亮一个灯，很多种情况可以触发
1. web中 io没配置对
2. ab反了 有乱码日志
3. 没日志(烧录多次固件有时候就这样) 彻底断电再插
4. 485坏了 没日志

##### 万用表测量485模块
给模型上电后(vcc 5v,gnd),其他都不接的情况下,测得rx tx电压都是4.5v以上说明模块可能坏了

- 正常通信的时候 485 【rx 5v】【tx 3.3】【B 0v】【A 3.8v】
- rx tx配置正常 485不连打印机 的时候 485 【rx 5v】【tx 3.3】【B 0v】【A 4.5v】两个灯不亮
- a b要是反了 日志现在没有乱码了 打印机重启会有一点点乱码
- rx tx配置如果错误 485不连打印机 的时候 485 【rx 3.3v】【tx 5v】【B 0v】【A 4.5v】 两个灯不亮
- 485不通电但是连接打印机 正常的时候 A 1.7 B 0v
- 485不通电 就是打印机正常的时候 A 3.3 B 0v

#### PCF8575 说明
https://github.com/RobTillaart/PCF8575
- 只支持单纯的io输入输出（1 或者 0）
- 支持2.5v~5.5v(板子上使用了AMS1117-3.3)
- 焊接背后【vcc-vdd】后(vcc和两个vdd引脚相通)
- 如果给vcc电压是3.3v或者5v 推荐【短接背后焊点】这样可以不经过【AMS1117】

##### 多个的话
0x20 (默认) 项目需要的其他三个按照下面进行配置就可以了

两个io模块以上需要修改 需要在背后进行短接 接法如下

| I2C 总线地址 | A2  | A1 | A0 |
|---|---|---|---|
| 0x20 不需要动默认就是 | GND | GND | GND |
| 0x21 | GND | GND | VCC |
| 0x22 | GND | VCC | GND |
| 0x23 | GND | VCC | VCC |
| 0x24 | VCC | GND | GND |
| 0x25 | VCC | GND | VCC |
| 0x26 | VCC | VCC | GND |
| 0x27 | VCC | VCC | VCC |

#### DERV8833（黑色） 说明
- 支持3v~10v 背后短接焊点 EEP ULT都可以不接（板子上的灯似乎无法关闭）
- EEP 默认高电平 低电平为睡眠模式(目前不知道 短接背后焊点 有什么用，默认是不短接的，让EEP低电平可以睡眠)
- ULT 默认高电平 为保护输出(过热或电流过大输出低电平)

## 有关于市面上的 BMCU 项目
- 【Top ams】【天枢TTC DMS】【Ams Lite Mini 485】 （价格便宜 手动制作难度低（以后不用了,零件还可以拿来做其他的））
- 【孔明】【怪兽】【BMCU pro】【NeMCU】 （pcb贴片 价格贵 手动制作难度高）

[130电机和370区别 https://b23.tv/GiIful5](https://b23.tv/GiIful5)

n20电机声音比tt(130)电机小一点，所以力也小一点（不推荐）

### 天枢TTC
之前使用此方案的，可以很方便迁移到本项目（只需要加 一个esp32 ）
- 功能: 【RP2024(无联网功能)】【微动】【tt电机】【n20电机】【屏幕控制】
- 群: 981655616
- [教程 https://my.feishu.cn/wiki/N4bXwJpWUirYBFkMr81cw0umn72](https://my.feishu.cn/wiki/N4bXwJpWUirYBFkMr81cw0umn72)
- [仓库 https://github.com/hu504011383/Tianshu](https://github.com/hu504011383/Tianshu)
- [tt模型 https://makerworld.com.cn/models/1418429](https://makerworld.com.cn/models/1418429)
- [TTC模型 https://makerworld.com.cn/models/2226484](https://makerworld.com.cn/models/2226484)

### Top ams
之前使用此方案的，可以沿用上述局域网换料方式，或增加 TTL 转 RS485 模块后改用有线 BambuBus
- 功能: 【esp32】【微动】【tt电机】【n20电机】【mqtt（局域网）方案（使用这个手机就不能发送模型打印了!!!）】
- 群: 882091399
- [教程 https://docs.qq.com/doc/DVkZIR0NtYUtsenB6](https://docs.qq.com/doc/DVkZIR0NtYUtsenB6)
- [仓库 https://github.com/nccrrv/Top-AMS](https://github.com/nccrrv/Top-AMS)
- [tt模型 https://makerworld.com.cn/models/1418429](https://makerworld.com.cn/models/1418429)

### Ams Lite Mini 485
比较旧了，具体的没了解
[教程 https://docs.qq.com/doc/DVm9tRkhkSXF1ZGZi](https://docs.qq.com/doc/DVm9tRkhkSXF1ZGZi)

### 孔明(主板使用ttl烧录)
- 功能: 【霍尔】【双微动】【370电机】
- 群 981889040
- [教程 https://b23.tv/zsuv8dt](https://b23.tv/zsuv8dt)

### 怪兽(比孔明的主板多了typec烧录(340芯片)(烧录更简单))
- 功能: 【霍尔】【双微动】【370电机】
- 群 1025731130
- [教程](https://b23.tv/F88rm5g)
- 26-10-17: 配件包价格 185(塑料)

### BMCU pro
- 功能: 【霍尔】【双微动】【370电机】【回卷】
- 群 735647789
- [教程 https://www.yuque.com/yuqueyonghu-yxa2f7/uv47x9](https://www.yuque.com/yuqueyonghu-yxa2f7/uv47x9)

### NeMCU
- 功能: 【web页面】【esp32】【全霍尔】【370电机】
- 群 851019565
- [组装教程 https://www.bilibili.com/video/BV1mV4n6MELF](https://www.bilibili.com/video/BV1mV4n6MELF)
- [模型地址 https://makerworld.com.cn/zh/models/3193216](https://makerworld.com.cn/zh/models/3193216)

### ap-ams
- 功能: 【打印机中齿轮不咬合，需要两个电机实现】【tt电机】
- [仓库: https://github.com/applenana/AP-AMS](https://github.com/applenana/AP-AMS)
- [组装教程 https://b23.tv/9hSzVES](https://b23.tv/9hSzVES)
- [模型地址 https://makerworld.com.cn/models/166504](https://makerworld.com.cn/models/166504)

### 波兰固件（原始项目）
[仓库](https://github.com/jarczakpawel/BMCU-C-PJARCZAK)

#### 和 BMCU-esp(本项目) 的区别
本项目基于【天枢TTC】
然后 天枢TTC 似乎是基于 BMCU-C-PJARCZAK 的 V9 PJarczak 2026/2/24 07:04 修改而来

### 其他
#### 最新版本支持（第一次打印有效）
https://github.com/Le-Maxime/BMCU-U
https://github.com/jarczakpawel/BMCU-Flasher

欢迎补充内容

### 目录结构

```
src/
├── main.cpp/h          # 程序入口：初始化各层并跑主循环
├── platform.cpp/h      # 平台适配层（HAL）：引脚映射、I2C、UART、看门狗、非易失存储
├── BMCU.cpp/h          # 自动材料更换控制核心（电机、微动、编码器模拟、AS5600）
├── BambuBus.cpp/h      # BambuBus 协议实现
├── Motor.cpp/h         # 电机驱动封装
├── io_config.cpp/h     # 电机/微动引脚配置：默认值、校验、可选引脚与标签
├── settings_storage.cpp/h  # 设置存储（当前格式、CRC32、默认值与加载）
├── project_presets.cpp/h   # 项目接线预设、校验、应用和当前配置匹配
├── log_bus.cpp/h        # 日志总线：两路环形缓冲 + 增量读取
├── web_config.cpp/h    # 网页管理（仅 ESP32，其它平台为空实现）
├── PCF8575_PinMap.cpp/h# PCF8575 GPIO 扩展
├── crc_bus.c/h         # BambuBus 收发 CRC8 / CRC16 查表校验（不依赖 lib/CRC）
└── version.h           # 固件版本与 OTA 板型键名（FW_VERSION / FW_TARGET）

web/index.html          # 管理页面，构建时内联脚本并 gzip 压缩后编入 ESP32 固件
web/ui.js、i18n.js       # 浏览器外观、语言偏好和界面翻译
web/manifest.webmanifest # 应用名称、图标和主屏幕启动方式
web/icons/              # 用户提供的团子图片压缩为 192/512/180 像素主屏幕 PNG 图标
web/sw.js、offline.html # 安全上下文的离线连接说明，不缓存设备控制台
scripts/prepare_web.py  # 打包网页与 PWA 资源，检查完整固件镜像的分区容量
```

### 主循环

```
setup():  日志/看门狗 → 加载设置 → 释放 USB 焊盘 → 按接线配置控制台 → GPIO/I2C → BMCU_init → web_config_init
loop():   喂狗 → BMCU_run（协议/总线） → 微动状态检查 → web_config_run（网页） → yield()
```

### 管理接口

`/api/status`、WebSocket 状态和 `/api/wifi` 成功响应中的 `ip` 保留 IPv4 地址，`ipv6` 优先返回全局地址，无全局地址时返回唯一本地地址（ULA），`ipv6_link_local` 返回链路本地地址。IPv6 字段不含方括号和网卡编号，未就绪时为空字符串。配网后网页先探测 IPv4，失败时轮换尝试已返回的 IPv6 地址

- **主要接口**：

| 接口 | 方法 | 用途 |
|---|---|---|
| `/manifest.webmanifest`、`/sw.js`、`/offline.html`、`/icons/*` | GET | 构建时编入固件的应用清单、Service Worker、离线说明和图标 |
| `/api/status` | GET | 运行状态、通道与电机状态、耗材颜色与透明度、并发上限等。`wifi_connected` 为设备实际的 WiFi 连接状态（布尔值）。`home_assistant.filament_selected` 表示是否选择耗材实体，`extruder_filament` 为 `true`（有料）、`false`（无料）或 `null`（未选、过期或未知）；`mdns` 为配置名称，`mdns_active` 为实际名称（离线或待更新时为空）；`total_switch` 中 `pressed_elapsed_s` 为持续压下秒数，`pause_elapsed_s` / `pause_timeout_s` 为暂停计时进度与对应超时，未压下或未开始对应计时的时长为 `-1` |
| `/api/ws-token` | GET | 获取本次启动的 WebSocket 连接凭据，沿用 HTTP 同源与 localhost 跨域限制，禁止缓存 |
| `/api/ws` | WebSocket，端口 81 | 订阅状态与霍尔增量历史，数据字段与对应 HTTP 接口一致 |
| `/api/settings` | GET | 统一读取设置；不再接受通用 POST，按下列入口分别保存 |
| `/api/channel/mode` | POST | 只提交一个 `cmN`（N 为从 0 起的启用通道，`0`=离线、`1`=在线、`2`=自动） |
| `/api/channel/timeout` | POST | 只提交一个 `toN`（N 为从 0 起的启用通道，3～30 秒），与 HA 退料超时共用保存逻辑 |
| `/api/channel/options` | POST | 原子保存通道运行参数，只提交有变化的 `motor_limit`、`manual_ms`、`auto_ms`、`feed_stop_delay_ms`、`feed_stop_interval_ms` |
| `/api/channel/wiring` | POST | 提交 `ams`、`io_clutch_enabled`、`io_clutch_active_level`、`io_clutch_engage_ms`、`io_clutch_release_ms`、`io_microswitch_active_level`、`io_buffer_switch_active_level`；每个启用通道必填 `io_swN`、`io_bufferN`、`io_hN`，独立电机模式另填 `io_mfN`、`io_mbN`，离合模式另填 `io_clutchN`、`io_shared_mf`、`io_shared_mb`。N 从 0 起，`255`=无，电平 `0`=低、`1`=高；不提交 `io_switch` |
| `/api/total-switch` | POST | 独立提交 `io_switch`、`total_switch_active_level`、`total_switch_feed_ms`、`total_switch_repeat`、`total_switch_pause_timeout_s`；间歇模式（`total_switch_repeat=1`）还须提交停机间隔 `total_switch_interval_ms`（1～29999 毫秒） |
| `/api/ams/identity` | POST | 同时提交一台 AMS 的 `ams_index`（0～3）、`serial` 和 `ams_version` |
| `/api/log/bus` | POST | 独立提交 BambuBus 原始报文日志开关 `buslog`（0 或 1） |
| `/api/ota/options` | POST | 提交更新源地址 `otaurl` 和自动检查开关 `otanotify`（0 或 1）中的一个或两个，不触发升级 |
| `/api/project-name` | GET / POST | 读取或保存网页项目名；POST 只接受表单字段 `project_name`（UTF-8，去掉首尾空白后最多 128 字节，空值恢复默认名）；成功响应返回当前 `project_name` |
| `/api/home-assistant` | GET | 读取 HA 配置，包含连接代次 `generation`、是否已选两个打印状态实体 `selected` 及可选的 `filament_entity`；令牌只返回是否已配置 |
| `/api/home-assistant` | POST | 第一步保存连接，只提交 `enabled`、`url`、`token`；空令牌保留原值 |
| `/api/home-assistant/selection` | POST | 第二步保存 `stage_entity`、`status_entity` 和当前连接的 `generation`；`filament_entity` 可选，省略保留，空串清除 |
| `/api/home-assistant/entities` | GET | 按 `offset`、`generation` 异步读取实体候选，`printer_id` 用于同机分组；首次刷新附 `refresh=1`，按 `ready` 和 `next_offset` 逐页获取 |
| `/api/home-assistant/channels` | GET | HA 已启用且设备已联网时返回 `id`、有效通道列表（含 `timeout` / `ready`）及设备 IP、运行秒数、固件与编译信息、Wi-Fi 信号和已检测环境传感器读数 |
| `/api/home-assistant/channels/{id}/motor` | POST | 提交单次点动，表单 `motor` 为从 0 起的通道，`dir` 为 1 或 -1；202 表示已排队 |
| `/api/home-assistant/channels/{id}/timeout` | POST | 仅接受单个 `toN` 表单字段，N 为从 0 起的有效通道，值为 3–30 的整数秒 |
| `/api/bus` | POST | 保存 BambuBus 接线与 RS485 模式，或双空 RX/TX 的局域网配对/换料参数，重启生效 |
| `/api/bus/test` | POST | 提交一次 485 模块发送测试，返回 202 表示已受理；未配置有线接线、测试进行中或总线有活动时返回 409。状态接口 `bus` 返回生效的 `rx`、`tx`、`de`，`bus.test` 含 `state`（`idle`、`running`、`completed`、`interrupted`）、`sent` 和 `total` |
| `/api/lan/channel` | POST | 已配对且空闲时确认当前装料通道，`channel` 为 0 基编号或 -1（未知），不启动电机 |
| `/api/lan/cancel` | POST | 提交停止局域网换料请求，由主循环停车并清除当前通道确认 |
| `/api/pcf` | POST | 保存 I2C 接线（SDA/SCL 同时有效才启用） |
| `/api/motor` | POST | 手动进退料或停止，提交 `motor` 和 `dir`（`1` 进料、`-1` 退料、`0` 停止）；点动沿用设备已保存的手动时长，不接受 `duration`；旧停止请求附带的 `duration` 会忽略 |
| `/api/motor/pullback-test` | POST | 启动退料时间检测，只提交 `motor`；固件确定退料限时，成功返回 `202` 和 `duration_ms`（毫秒）；停止仍用 `/api/motor` |
| `/api/scan` | GET | 扫描 WiFi |
| `/api/wifi` / `/api/mdns` / `/api/forget` | POST | 保存 WiFi / 保存 mDNS 名称 / 清除 WiFi |
| `/api/wifi/led` | POST | 表单字段 `enabled` 为 `0`（关闭）或 `1`（开启），保存后立即生效。响应和 `/api/status` 提供布尔字段 `wifi_led_enabled` |
| `/api/log` | GET | 增量拉取日志（`dl=1` 下载附件） |
| `/api/hall` | GET | 霍尔当前值、短期均值与增量历史；通道的 `avg_1s` / `avg_5s` 为近 1 秒 / 5 秒有效样本平均 ADC 值，无有效样本返回 `null` |
| `/api/hall/detection` | POST | 保存单通道霍尔 ADC 上下限与无转动超时，字段和状态见霍尔停转检测说明 |
| `/api/ota/check` | POST / GET | POST 启动或加入后台版本检查，设备未连接 WiFi 时返回 503。关闭自动提示时普通 POST 返回跳过结果，可用 `force=1` 手动检查。GET 携带 `id` 查询进度和结果，两者均无需维护状态 |
| `/api/ota/pull` / `upload` | POST | 在线更新 / 本地上传，要求满足维护条件且没有正在执行的版本检查。在线更新还要求设备已连接 WiFi |
| `/api/reboot` | GET | 重启 |
| `/api/factory` | POST | 恢复默认设置 |
