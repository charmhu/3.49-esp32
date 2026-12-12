# LCD349_V2_LVGL_Test — 3.49″ LCD 驱动板 V2.0 整板验证工程

基于微雪 `ESP32-S3-Touch-LCD-3.49-V2 / ESP-IDF / 10_LVGL_V9_Test` 的架构改写，
引脚与位序按**你自己设计的 V2.0 板**（`3.49寸屏幕驱动板V2.0原理图_Schematic1_2026-12-01.pdf`）重新配置。

目标：**一烧进去就知道板子哪块通了、哪块没通**，而不是只看到一张 demo 图。

---

## 1. 烧录前必须先确认（这三项错了会白忙一晚上）

| 项目 | 你实际贴的是 | 对应宏 | 现象 |
|---|---|---|---|
| D0/D1 位序 | **R47 + R48**（出厂默认） | `BSP_LCD_SWAP_D0_D1 = 1` | 错 → 一直花屏、命令全无反应，但触摸正常 |
| | R52 + R70 | `BSP_LCD_SWAP_D0_D1 = 0` | 同上 |
| D2/D3 位序 | **R71 + R72**（直连） | `BSP_LCD_SWAP_D2_D3 = 0` | 贴错 → 偏色/噪点 |
| IM 模式 | **IM3=1 IM2=0 IM1=1 IM0=0** | 硬件 0Ω，无软件开关 | 错 → 全黑，但触摸可能正常 |

IM 的正确贴法（对应 V2.0 位号）：

```
IM3 (J1.4)  → 贴 R15 (0Ω→3V3)，不贴 R32      100K R33 贴
IM2 (J1.5)  → 贴 R41 (0Ω→GND)，不贴 R34      100K R42 贴
IM1 (J1.51) → 贴 R16 (0Ω→3V3)，不贴 R17      100K R18 贴
IM0 (J1.47) → 贴 R45 (0Ω→GND)，不贴 R44      100K R46 贴
```

上电后可用万用表直接量 J1.4 / J1.5 / J1.51 / J1.47，应是 **3.3V / 0V / 3.3V / 0V**。

屏型号：**华夏彩光电 H0349S001T001 V1**（驱动 IC 就是 AXS15231B，57P 0.3mm FPC，
配 FH26W-57S-0.3SHW；规格书里 IM[3:0]=1010 即 QSPI，与本板 IM 贴法一致）。

规格书 §4 的 FPC 管脚：27=VS/QSPI_DIN2、28=DE/QSPI_DIN3、29=`DIN_SDA`、30=`DIN_SDA_DUAL`、
31=SCL、32=CSX。

⚠ **规格书对 29/30 的命名与实物不符，以下为实测定案。** 同一块屏插到微雪
ESP32-S3-Touch-LCD-3.49 V2 模块上点亮成功，微雪原理图屏座子接线为
`27=D2(IO13) 28=D3(IO14) 29=D1(IO12) 30=D0(IO11) 31=SCL(IO10) 32=CS(IO9)`，
其固件 `DATA0=GPIO11` 正落在**第 30 脚**。所以这颗面板的 QSPI 命令通道实际在
**FPC 第 30 脚**。

**为什么 data0 落点决定一切**：ESP-IDF 的 `quad_mode` 只对数据阶段开 4 线，
命令阶段始终是单线、只走 data0（见 `esp_lcd_panel_io_spi.c`，`SPI_TRANS_MODE_QIO`
只加在 tx_color 上）。data0 落错脚 → 命令一条都进不去 → 屏有电、有噪点、
`0x28/0x29` 毫无反应、触摸却正常（触摸走 I²C，与 QSPI 无关）。这正是本板首版的故障。

因此出厂默认组 **R47 + R48** 要配 `BSP_LCD_SWAP_D0_D1 = 1`
（data0→IO12→J1.30）；改贴 R52+R70（J1.29=IO12、J1.30=IO11）时改成 0。
两种位序都只是 GPIO matrix 映射，不用拆电阻。

---

## 2. 编译烧录

```bash
cd LCD349_V2_LVGL_Test
idf.py set-target esp32s3
idf.py build
idf.py -p COMx flash monitor
```

要求 **ESP-IDF ≥ 5.3**（本工程在 5.5.6 上验证过依赖锁定）。

`managed_components/` 与 `dependencies.lock` 已随工程一起提供（LVGL 9.5.0 /
esp_lcd_axs15231b 1.0.1 / esp_lcd_touch 1.2.1），**离线可直接 build**。
若组件管理器仍提示重新解析，说明 `main/idf_component.yml` 被改过，联网跑一次即可。

### 已实际编译验证（不是"应该能编过"）

```
ESP-IDF 5.5.6 / xtensa-esp-elf 14.2.0 / cmake 3.30.2 / ninja 1.12.1
1874 个构建目标全部通过，0 error 0 warning
lcd349_v2_lvgl_test.bin = 819,056 B (799.9 KB)，app 分区 8MB，剩余 90%
bootloader.bin          = 20,464 B，剩余 38%
```

已确认生效的关键配置：

| 配置项 | 值 |
|---|---|
| `CONFIG_IDF_TARGET` | `esp32s3` |
| `CONFIG_ESPTOOLPY_FLASHSIZE` | `16MB` |
| `CONFIG_SPIRAM_MODE_OCT` / `SPEED_80M` | 已开（N16R8） |
| `CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ` | `240` |
| `CONFIG_ESP_MAIN_TASK_STACK_SIZE` | `16384` |
| `CONFIG_LV_COLOR_DEPTH_16` / `LV_MEM_SIZE` | RGB565 / 64 KB |
| `CONFIG_LV_USE_DEMO_WIDGETS` | `y` |
| `CONFIG_PARTITION_TABLE_CUSTOM` | `partitions.csv` |

> 若你的机器上 `idf.py` 报 `constraints ... doesn't exist` 或
> `ninja/make not available`，说明 IDF 安装脚本没跑完整，直接用
> **ESP-IDF 官方 PowerShell / CMD 环境**打开再 build 即可，与工程本身无关。

### 2.1 不想编译？直接烧 `prebuilt/`

`prebuilt/` 里是上面这次编译的原始产物，不用装 IDF 也能烧：

```bash
# 在工程目录下，把 COM5 换成你的口
python -m esptool --chip esp32s3 -p COM5 -b 460800 \
  --before default_reset --after hard_reset write_flash \
  --flash_mode dio --flash_size 16MB --flash_freq 80m \
  0x0     prebuilt/bootloader.bin \
  0x8000  prebuilt/partition-table.bin \
  0x10000 prebuilt/lcd349_v2_lvgl_test.bin
```

`python -m esptool` 用任意 Python 3 装 `pip install esptool` 即可，不需要 ESP-IDF。



---

## 3. 上电后你会看到什么

### 3.1 串口（115200）

```
==============================================================
  ESP32-S3-LCD-3.49 V2.0 (AXS15231B 172x640 QSPI)
  屏  : AXS15231B 172x640  QSPI  CS=IO9 SCLK=IO10 D0..D3=IO11/12/13/14
  位序: SWAP_D0D1=1（贴 R47+R48 时为 1，data0→IO12→J1.30）  SWAP_D2D3=0  20 MHz
  复位: IO15（R30 10k 上拉，低有效）
  背光: IO8 → U3(AP3032) CTRL，LEDC 25000 Hz / 10 bit，上限 60%
  I²C : SCL=IO18 SDA=IO17  TP@0x3B  TCA9538@0x70  TP_INT=IO16
==============================================================
芯片: ESP32-S3, 2 core(s), rev v0.2
Flash: 16 MB   PSRAM: 8192 KB   内部RAM剩余: 3xx KB
──────── 阶段 1-I2C（t=0.12 s）────────
I²C 扫描 (SCL=IO18 SDA=IO17 400kHz)：
  0x3B  AXS15231B 触摸
  0x70  TCA9538 扩展器/拨码
```

判据：
- **只有 0x3B 没有 0x70** → 正常（你只焊了屏部分，U13 还没焊）
- **一片都没有** → 查 3V3、R19/R20 2.2k 上拉、SDA/SCL 是否焊反
- **有 0x3B 但触摸不响应** → 查 R83（TP_INT 0Ω）、R21（10k 上拉）

### 3.2 屏幕：五画面自检（约 4 秒）

| 画面 | 正常表现 | 异常指向 |
|---|---|---|
| ① 红/绿/蓝/白/黑 纯色 | 整屏均匀，无噪点无竖条 | 花屏 → 位序（D0/D1） |
| ② 16 级灰阶竖条 | 由黑到白平滑过渡 | 反相/断层 → RGB565 字节序 |
| ③ **1px 棋盘格** | 细密均匀黑白格（远看接近灰，正常） | **条纹/大色块/半屏偏移 → 位序或某根线虚焊** |
| ④ 四角 + 中心十字 | 白块正好在四角内沿 | 镜像/偏移 → 座子或原点 |
| ⑤ 逐行扫描 | 白条从上到下匀速 | 跳行/重影 → 行地址、QSPI 时钟 |

棋盘格是这块板**最灵敏的探针**：纯色看起来正常但棋盘一格就露馅的情况很常见。

### 3.3 测试主页（自检后自动进入）

```
LCD 3.49 V2.0
172x640 QSPI
──────────────
LCD   : OK 172x640
I2C   : 2 devs
TOUCH : IDLE / PRESS / OFFLINE
BL    : 60%
raw   : 1234,567
x,y   : 85,320

┌──────────────┐
│ TL          TR│
│              │   ← 白色画板，手指滑动落蓝点
│      ●       │
│              │
│ BL          BR│
└──────────────┘
BL  ▬▬▬▬▬●▬▬▬
[  LVGL DEMO  ]
```

- **白色画板滑动** → 蓝点跟随，上方 `x,y` 实时变化。这是判断触摸映射对不对的唯一可靠办法。
- **点 LVGL DEMO** → 跑微雪同款 `lv_demo_widgets`（复位后回到本页）。
- **拖 BL 滑块** → 背光 0~100%（受 `BSP_BL_MAX_PERCENT` 限制，默认 60）。

> 界面文字全是英文：LVGL 默认字体没有中文字形，写中文只会显示方块。
> 串口日志是中文，因为控制台是 UTF-8。

---

## 4. 触摸方向不对怎么调

`user_config.h` 第 5 节，只改开关不动逻辑：

```c
#define BSP_TP_SWAP_XY      1   /* 竖屏必须 1：屏幕 X = raw_y，屏幕 Y = 639 - raw_x */
#define BSP_TP_FLIP_X       0   /* 左右反了改 1 */
#define BSP_TP_FLIP_Y       0   /* 上下反了改 1 */
```

校准方法：点画板左上角（TL），`x,y` 应接近 `(0,0)`；点右下角（BR）应接近 `(171,639)`。
若点左上角显示 `(171,639)`，就是 X/Y 各反了一次 → 两个 FLIP 都改 1。

---

## 5. 和微雪官方板的硬件差异（为什么代码不能直接照抄）

| 信号 | 微雪 V2 板 | 本板 V2.0 | 本工程怎么处理 |
|---|---|---|---|
| LCD_RST | TCA9554 P5 | **IO15 直连** | GPIO 手动复位，不用扩展器 |
| 背光 | TCA9554 P1 使能 + IO42 PWM | **IO8 单路 PWM** | 无使能脚，占空比即亮度 |
| 触摸中断 | TCA9554 P0 | **IO16 直连** | 只读电平做诊断，不依赖 INT |
| 扩展器 | TCA9554 @0x20 (48/47) | **TCA9538 @0x70 (18/17)** | 直接读写寄存器，不引组件 |
| 触摸 I²C | 独立 port1 (18/17) | **与扩展器共用 18/17** | 一条总线两个设备 |
| 触摸地址 | 0x3B | **0x3B** | 同一颗屏内触摸 IC |
| QSPI 位序 | DATA0=IO11（他们 J1.30） | **DATA0=IO12（本板 J1.30）** | `BSP_LCD_SWAP_D0_D1=1`，落点必须同为第 30 脚 |

结论：**本板没有扩展器参与显示链路**，复位/背光/中断全是普通 GPIO，
上电时序比微雪板更确定，少一层 I²C 依赖。

---

## 6. 文件结构

```
LCD349_V2_LVGL_Test/
├── CMakeLists.txt
├── partitions.csv              app 8MB（16MB flash）
├── sdkconfig.defaults          N16R8 / Octal PSRAM 80M / LVGL v9 / 16KB main 栈
├── dependencies.lock           依赖锁定，离线可 build
├── managed_components/         LVGL 9.5 + axs15231b + esp_lcd_touch
├── prebuilt/                   ★ 已编译好的三个 bin，可跳过编译直接烧
└── main/
    ├── user_config.h           ★ 唯一改板参数的入口（引脚/位序/时钟/亮度）
    ├── bsp_lcd.c/.h            QSPI + AP3032 背光 + LVGL v9 端口
    ├── bsp_i2c.c/.h            I²C 总线 + 扫描 + TCA9538 拨码
    ├── bsp_touch.c/.h          AXS15231B 触摸（0xB5AB 协议，与微雪一致）
    ├── selftest.c/.h           五画面硬件自检
    ├── ui_test.c/.h            LVGL 测试主页
    └── main.c                  分阶段流程 + 飞行记录仪 + 心跳
```

---

## 7. 排查顺序（照这个顺序走，不要跳步）

> **自检一开始（背光已亮）屏幕会“黑一下再亮”两次，每次约 0.6 s**：这是
> `selftest_run()` 开头的命令通路探针（发 `0x28`/`0x29` 关/开显示；
> 该组件里 `esp_lcd_panel_disp_on_off(p, true)` 对应 0x28 关、`false` 对应 0x29 开）。
> - **有闪烁** → 命令进得去面板，花屏的原因在像素格式/位序（COLMOD、`SWAP_D0_D1`、`SWAP_D2_D3`）
> - **完全不闪、一直花** → 命令根本没进面板（IM[3:0]、CS/SCLK、RSTN、QSPI 时钟）

### 7.1 两个容易踩的坑（都实际发生过）

**① 烧录时不要手写 `--flash_size 8MB`。** 模组是 N16R8（16 MB Flash），
`partitions.csv` 的 app 分区是 `0x10000 + 8 MB`，正好占满 16 MB。一旦用
`--flash_size 8MB` 烧，esptool 会把 bootloader 镜像头里的容量改成 8 MB，
而 `CONFIG_ESPTOOLPY_HEADER_FLASHSIZE_UPDATE` 没开时 bootloader 只信镜像头，
于是直接拒绝加载并无限重启：

```
E flash_parts: partition 2 invalid - offset 0x10000 size 0x800000 exceeds flash chip size 0x800000
E boot: Failed to verify partition table
```

表现是屏幕一直花、串口刷屏重启，很容易误判成“屏的问题”。正确做法是
`idf.py -p COMx flash`，或者写 flash 时**不要**传 `--flash_mode/--flash_size/--flash_freq`。

**② 纯输出管脚读不回电平。** `gpio_config()` 配成 `GPIO_MODE_OUTPUT` 时会调用
`gpio_input_disable()`，此时 `gpio_get_level()` 恒返回 0。想回读某个输出脚的真实电平
（例如 LCD_RST 到底有没有被拉低），必须用 `GPIO_MODE_INPUT_OUTPUT`。

### 7.2 开机自动打印的硬件探针

`bsp_lcd_hw_probe()` 在屏复位后和背光点亮后各打一行：

```
[HW探针/屏复位后] SCL(IO18)=1 SDA(IO17)=1 RST(IO15)=1 | TE 未贴 R82，跳过
```

- `RST=1` → 复位确实释放了，可以排除“屏被按在复位里”。
- `SDA=0` 且串口刷 `i2c.master: I2C transaction timeout` → 总线被某个器件拉死，
  查 0x3B 是否贴装、R19/R20 上拉是否真的 2.2k（只靠芯片内部 ~45k 上拉跑 400 kHz 会时好时坏，
  可先把 `BSP_I2C_HZ` 降到 100 kHz 验证）。
- **TE 恒为 0 不算证据**：R82 默认不贴，且面板要先收到 `0x35(TEON)` 才输出帧同步。
  只有贴上 R82 并把 `BSP_LCD_TE_FITTED` 改成 1，TE 边沿才能当“面板在扫描”的判据。

```
屏全黑
├─ 背光也不亮 ──────────→ 查 +5V、U3(AP3032)、IO8 有无 PWM
│                          （万用表量 VLED+ 是否 >20V）
├─ 背光亮但无画面
│   ├─ 量 J1.4/5/51/47 = 3.3/0/3.3/0 ？ 否 → IM 贴错
│   ├─ 是 → 串口有 "QSPI 屏就绪" ？ 否 → CS(IO9)/SCLK(IO10) 虚焊
│   └─ 是 → 一直花屏/条纹 → 位序：贴 R47+R48 就要 SWAP_D0_D1=1、贴 R52+R70 才是 0
│            （data0 必须落 FPC 第 30 脚，命令是单线走 data0；规格书标的 29 脚与实物不符）
├─ 画面有但花屏/噪点
│   ├─ 先降 BSP_LCD_PCLK_HZ 到 10MHz 再试
│   │   ├─ 10MHz 干净 → 信号完整性问题（无源端串阻），就固定用低频
│   │   └─ 10MHz 还花 → 位序 / 虚焊 / 电源
│   └─ 红蓝互换 → 翻 BSP_LCD_RGB565_SWAP
└─ 显示正常但触摸不动
    ├─ I²C 扫描有没有 0x3B ？ 没有 → FPC 没插到位 / R19 R20 没贴
    ├─ 有 0x3B → 量 TP_INT(IO16) 空闲应为 3.3V
    └─ 坐标乱 → 调 BSP_TP_SWAP_XY / FLIP_X / FLIP_Y
```

### 7.3 绕开 SPI 外设的位翻转测试（`bsp_lcd_bitbang_cmd_test`）

“命令进不去”有两种完全不同的原因：ESP-IDF 的 SPI/panel_io 配置不对，或者信号压根没到面板。
用 GPIO 手工打 QSPI 帧可以把这个变量彻底摘掉——不经过 SPI 外设，只用 CS/SCLK/SDA0，
约 170 kHz，背光已点亮时在 `bsp_lcd_init()` 之前跑。它会做两件事：

1. 灌 20 行纯红（`0x02` + `0x2C` 后继续往 SDA 灌 RGB565）→ 屏顶部应出现红条；
2. 发 `0x28`/`0x29` 各 4 次 → 整屏应灭/亮 4 次。

判读：

- **红条出现** → 命令和像素通路全通，问题在 ESP-IDF 的 SPI 外设/驱动层，`SWAP_D0_D1` 也就不用再怀疑；
- **只灭/亮、没有红条** → 命令通了、像素数据格式或色深不对（COLMOD / `BSP_LCD_RGB565_SWAP`）；
- **两者都没有** → 面板确实没收到帧，只剩 FPC 触点、0Ω 贴装、屏模块三处。

> ⚠ **这里踩过一次大坑，别再踩**：QSPI 写命令帧是 `0x02` 打头，**DCS 命令必须紧跟在第 2 个字节**，
> 即 `0x02, cmd, 0x00, 0x00`。依据是 `esp_lcd_axs15231b.c` 的 `tx_param()`：
> `lcd_cmd = (0x02 << 24) | (cmd << 8)`。早期版本写成 `0x02, 0x00, cmd, 0x00`，
> 面板拿到的命令是 `0x00`(NOP)，于是“位翻转也没反应”这个结论是假的。
> 同理，读帧是 `0x03`(或 `0x0B`) → `0x04`(RDDID) → dummy，**读的引脚必须关掉内部上拉**，
> 否则“全 0xFF”既可能是线断也可能是面板没应答，无法区分。

### 7.4 静态电平引脚映射测试（`BSP_LCD_PIN_MAP_TEST`）

串口里那些 `[SHORT]`/`[ADC]` 探针都是“读”：读不到只能说明面板没应答，证明不了线通不通。
把 `user_config.h` 里的 `BSP_LCD_PIN_MAP_TEST` 改成 1，`main` 会在屏初始化前把
CS/SCLK/D0..D3 六根全部强驱低，再**逐根拉高 5 秒**并在串口点名（共 30 秒），
这 30 秒里拿万用表逐个量 FPC 座焊盘即可：

| 串口说“只有 IOx 为高” | 该读到 3.3V 的焊盘 |
|---|---|
| IO9  | J1.32 (CSX)  |
| IO10 | J1.31 (SCL)  |
| IO11 | J1.29 (DIN_SDA) |
| IO12 | J1.30 (DIN_SDA_DUAL) |
| IO13 | J1.27 (QSPI_DIN2) |
| IO14 | J1.28 (QSPI_DIN3) |

- 点名的焊盘≈0 V → 这根网络断了（0Ω 没贴 / 虚焊 / FPC 触点没接触）；
- 点名的那根 3.3 V，相邻焊盘也 3.3 V → 两根并到一起（R47/R48 与 R52/R70 同时贴）；
- 确认 IO11 落 J1.29、IO12 落 J1.30（即 R47+R48 组）时，
  面板命令通道在第 30 脚 → `BSP_LCD_SWAP_D0_D1` 必须是 **1**。

> `[ADC]` 三态探针的读数不可信（IO9/IO10 三种上下拉状态都读到 3300 mV，物理上不可能），
> 已在 `main.c` 里注释掉调用，只留函数备查。

### 7.5 弱偏置接触测试（`BSP_LCD_CONTACT_BIAS_TEST`）

当「0Ω 两端都通、J1 焊盘也跟着正确的 IO 变高」时，板级走线到连接器焊盘这一段已经排除，
剩下唯一没验过的是**连接器触点 ↔ FPC 金手指**那一毫米。这个测试专门打这一段。

原理：面板 IC 的焊盘自带内部偏置（手册焊盘表）——`CSX`/`SCL` 内部上拉、
`DIN_SDA`/`DIN_SDA_DUAL` 内部下拉。ESP32 的片内上下拉约 45 kΩ，和它是同一量级。
于是用**相反方向**的弱偏置去拉这根脚：

- 这根网络接到了面板 → 两颗电阻分压 → 万用表读到**中间电压**（约 1.0~2.4 V）；
- 没接到面板 → 没有对方分压 → 电压被拉到底，**≈0V 或 ≈3.3V**。

每根保持 20 秒，量对应 J1 焊盘即可。判据只认「是否贴到轨」，不看具体数值
（分压比取决于两颗内部电阻的实际阻值，可能相差一倍）。

| J1 焊盘 | 网络 | ESP 偏置 | 接了 | 没接 |
|---|---|---|---|---|
| J1.32 | CSX | 内部下拉 | 1.0~2.4 V | ≈0 V |
| J1.31 | SCL | 内部下拉 | 1.0~2.4 V | ≈0 V |
| J1.29 | DIN_SDA | 内部上拉 | 1.0~2.4 V | ≈3.3 V |
| J1.30 | DIN_SDA_DUAL | 内部上拉 | 1.0~2.4 V | ≈3.3 V |

> 注意 ESP 侧的逻辑读回值**不能**当判据：分压后的中间电平对 CMOS 输入是未定义的，
> 读到 0 或 1 都正常。必须看万用表的实际电压。

---

## 8. 已知限制

- **没有 TE 同步**：R82 默认不贴，`LCD_TE` 只留了引脚定义（`BSP_LCD_TE_FITTED=0`）。
  撕裂在高刷新动画下可见，静态界面与 demo 不受影响。
- **背光上限 60%**：`BSP_BL_MAX_PERCENT`。确认画面稳定后可改 100。
  背光是 6 串 1 并、20mA，P ≈ 0.39 W，对 Type-C 500mA 口没有压力，
  限流只为降低眩光便于观察噪点。
- **RS485 / CAN / microSD / 拨码** 本工程不测（U13 未焊时 I²C 只会有 0x3B，属正常）。
- **实际色深是 16 位（65K 色）**：规格书写的是 16.7M 色 / MIPI 18bit，那指的是 RGB/DBI 接口；
  QSPI 这条路上 AXS15231B 跑的是 16bpp（微雪官方例程也是 16bpp + RGB565，点屏没问题）。
  要用 18bpp 需另发 `0x3A=0x66` 并让 LVGL 出 18 位数据，属后续画质优化，不是点屏必需。
- **`lv_demo_widgets` 进去后回不来**，只能按复位键。这是 demo 的设计，不是 bug。
