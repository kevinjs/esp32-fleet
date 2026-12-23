/*
 * SPDX-FileCopyrightText: 2026 Calvin
 * SPDX-License-Identifier: MIT
 */

/*
 * dash_scene：车载仪表"帧预算验证"场景（第 2 轮：预渲染 + 贴图）
 *
 * 第 1 轮结论（logs/dash-poc-2.log）：瓶颈不是 QSPI 带宽，而是 LVGL 的通用光栅化。
 * 分项：地平线 3.1ms、道路 17~21ms（96 个三角形）、外环 6.1~7.7ms（6 条弧）、
 * 仪表 3.1ms，合计 29~36ms；而 293~350KB/帧的窗口传输只要 7~9ms。
 *
 * 所以这一轮换架构，验证"预渲染 + 贴图"能不能把光栅化压下去：
 *   1) 静态层（背景 + 地平线底 + 六段外环底 + 仪表盘）一次性画进 PSRAM 里的
 *      466x466 RGB565 canvas，每帧只做一次整块 blit（无 alpha，memcpy 级）；
 *   2) 道路虚线做成 3 档尺寸的 ARGB8888 精灵（远/中/近），每帧只 blit；
 *   3) 只有"变化的部分"走绘制：地平线高光 2 个胶囊、外环高亮弧（只画变亮的
 *      那几段）、G 小球 2 个圆。
 *
 * A/B 还是两种标脏写法：A = 整页宽 466，B = 定宽 300/160，用来对比带宽与残影。
 */
#include "dash_scene.h"

#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "lvgl.h"

#define SCREEN      466
#define CX          233.0f
#define CY          233.0f

/* 设计稿(360) -> 实际(466)：×1.2944 */
#define HORIZON_Y   134.0f     /* 投影原点（消失点高度）：路面所有公式都以它为基准 */
/*
 * 画出来的地平线（光带中心 + 放射细线的淡入起点）比投影原点低 28px 左右。
 *
 * 原因：标线的最小可见长度（DASH_LEN_MIN）决定了最上面那段只能到投影原点往下
 * sqrt(K·len_min/L) ≈ 27px 处（间隙只跟"最小可见长度 / 段长"有关，与 H 无关，
 * 改 H 只会把整条路等比缩放）。所以"减少道路尽头与地平线的间隙"只能把地平线
 * 本身挪到道路尽头，而不是改投影。
 * 挪下来之后 134~162 之间不再有任何路面内容，视觉上就是天空，自洽。
 */
#define HORIZON_VIS_Y 162.0f
#define ROAD_TOP    144.0f
#define ROAD_BOT    352.0f     /* 路面投影的几何下端（u=1 的落点），不是可见下沿 */
#define ROAD_DRAW_BOT 316.0f   /* 可见下沿：最靠近屏幕的那一格虚线整格不画，让开刻度盘 */
/* 远端那个 V 口的宽度 = 2×ROAD_OFF0：18 时开口 36px，顶到地平线还留一个大口子；
 * 11 时 22px，两条车道线在远端明显收拢，但又不在屏内交汇（交汇会顶出一个尖）。 */
#define ROAD_OFF0   11.0f      /* 地平线处的车道半宽 */
#define ROAD_HALF_BOT 156.0f   /* u=1 处的车道半宽：比设计稿再放开一点，两条线更分得开 */
#define ROAD_LB     3.0f       /* 曲率过渡长度（z 单位，z=1 对应 u=1）：越小弯越早发育 */
#define HX_MAX      170.0f     /* 满舵时消失点（红色高光中心）的横向位移 px */
#define ROAD_CURVE_TAU 0.20f   /* 转向 -> 曲率的跟随时间常数（s） */
/*
 * 曲率由"横摆角速度"驱动，不再用横向加速度（s_ay）。
 * 理由：转弯在视觉上本来就是航向变化率，而且陀螺对倾斜完全免疫 ——
 * 人自己歪、手抖、路面颠，都不会把路面掰弯；用 s_ay 则会把"身体侧倾"
 * 当成"转弯"（椅子上左转会看到路面往右掰，就是倾斜泄漏）。
 *
 * YAW_FULL 的取法：这个值直接决定"方向盘打多少，路弯多少"。
 *
 * 1.0.0 取 60 dps，是按"20 km/h 直角弯约 40 dps"估的纸面上限；实车跑下来这个
 * 上限太高 —— 90° 路口（实测横摆 20 dps 上下）只走到满舵的 1/3，掉头才勉强
 * 1/2，观感像路面不肯跟着转。
 *
 * 现在按实车重标到 30 dps 满舵：直角弯 2/3~1（跟车速有关），掉头必满；
 * 60 km/h 的 0.3 G 大弯约 10 dps，仍只走 1/3，高速巡航不会满屏乱甩。
 * 台面/手持测试会更早打满（转身 30~60 dps），那是测试台的量级问题，
 * 不要再为了台面手感把这个值调回去 —— 以车上的观感为准。
 */
#define YAW_FULL    30.0f      /* 横摆角速度到这个值 = 满舵（s_curve 夹到 ±1） */
#define BLUR_ACCEL  0.70f      /* 纵向加速度到这个值 = 拖影拉满 */
#define BLUR_DECEL  2.60f      /* 减速方向的分母：-0.65 G 时 blur ≈ -0.25 */
#define BLUR_TAU    0.12f      /* 拖影跟随时间常数（s） */
/*
 * 拖影只在"明显加速"时出现：s_blur 低于 TRAIL_DEAD 一律当匀速（拖影收成 0），
 * 之后线性涨到 1.0（满加速）时拖尾铺满烘焙长度。按 BLUR_ACCEL=0.70 换算，
 * 死区 0.25 对应纵向加速度约 0.175 G —— 巡航/匀速时画面上没有加力拖影，
 * 这正是"视觉暂留"该有的样子：间隙清楚，加速才被拖长填满。
 */
#define TRAIL_DEAD  0.25f
#define TAIL_MAX_PX   24.0f    /* 单块拖尾的绝对长度上限（拉满时的近端长度，别顶到外环） */
/*
 * 地平线光带：横向一直铺到盘面内圈（r≈186）才收，纵向只有十几像素 ——
 * 形状是"梭形"而不是椭圆：白热细丝几乎铺满半长，两侧收成尖角。
 * 半长不能再大：r>186 就是刻度和外环，光带会糊到刻度上。
 */
#define GLOW_HALF_W 186.0f     /* 光带横向半长 */
#define GLOW_W_MAX  372        /* 光带精灵宽度：= 2×GLOW_HALF_W */
#define GLOW_H       56        /* 精灵高度：纵向半高 15px + 余量 */
#define GLOW_R_IN   176.0f     /* 径向淡出内径（与车道虚线同一套收边） */
#define GLOW_R_OUT  194.0f     /* 径向淡出外径：正好压在刻度内圈上，Alpha 归零 */
/*
 * 车道标线外侧的放射细线：同一条透视公式 x = cx(u) ± f·off(u)，
 * 所以它们和车道虚线条共用同一个消失点（s_curve=0 时都在 y≈124 交汇），
 * 转弯时随中心线一起弯，不需要单独的方向逻辑。f 越大越靠外、越早被圆盘切掉。
 *
 * 每侧两根就够：4 根实测太密，反而抢标线的注意力。两根按"等角扇"排
 * （两根之间的夹角 ≈ 内根与车道线的夹角），越靠外越早被圆盘切掉，形成放射的层次。
 */
#define HAIR_N       2
#define HAIR_Y0      150       /* 精灵顶边（134~162 是天空；这里只保证不越界，alpha 由 kin 淡出到 0） */
#define HAIR_Y1      316       /* 可见下沿（与 ROAD_DRAW_BOT 相同） */
#define HAIR_H       (HAIR_Y1 - HAIR_Y0 + 1)
#define HAIR_HALF_W  187       /* 撑住 r<186 的所有内容，转弯位移也在里面（奇数让 ox 落成偶数） */
#define HAIR_W       (HAIR_HALF_W * 2)
#define HAIR_R_IN    166.0f
#define HAIR_R_OUT   186.0f
#define RING_R      218.0f
#define RING_W      4.0f
#define GAUGE_Y     358.0f     /* 计心：底沿 420，刚好在底部刻度内圈 427 之上 */
#define GAUGE_R     62.0f
#define G_NUM_Y     261.0f
/* 每帧要重画的仪表竖向范围：圆环 + G 小球的最大行程（|a|≤0.8 × 46px + 球半径） */
#define GAUGE_BAND_TOP (GAUGE_Y - GAUGE_R - 4.0f)
#define GAUGE_BAND_BOT (GAUGE_Y + GAUGE_R + 6.0f)

/* 刻度环：72 格 / 5°，主刻度每 6 格（30°），尺寸按设计稿 ×1.2944 换算 */
#define TICK_STEP       5.0f
#define TICK_N          72
#define TICK_MAJOR_EVERY 6
#define TICK_R_OUT      212.0f
#define TICK_RIN_MINOR  205.0f
#define TICK_RIN_MAJOR  194.0f
#define TICK_W_MINOR    2.0f
#define TICK_W_MAJOR    3.0f

/*
 * 点亮刻度：**长度与灰刻度完全一致**，只加宽一点把灰刻度盖住。
 *
 * 早先内侧多 3px、外侧多 1px（202/213 vs 205/212），本意是"连灰边一起盖住"，
 * 代价是每点亮一格，那根刻度就向外长 1px、向内长 3px —— 转弯时左右两侧的
 * 刻度是从 0° 往 ±75° 一格一格点亮的，走到表盘上下那几格，这个"长出去"就是
 * 竖直方向 1~4px 的伸缩，看着就是标尺在抽。长度一致以后，点亮只改颜色不改形状。
 */
#define TICK_RIN_LIT_MINOR TICK_RIN_MINOR
#define TICK_RIN_LIT_MAJOR TICK_RIN_MAJOR
#define TICK_ROUT_LIT      TICK_R_OUT
#define TICK_W_LIT_MINOR   3.0f
#define TICK_W_LIT_MAJOR   3.8f
/*
 * 一格 0.05 G。原来 0.1 G 一格，实车上 0.3 G 的转弯只点 3 格（15°），在 72 格表盘上
 * 几乎看不出来；减半后同一个弯点 6 格（30°），急刹 0.6 G 点 12 格，15 格封顶对应 0.75 G。
 */
#define TICK_G_STEP     0.05f     /* 一格 = 0.05 G */
#define TICK_MAX_N      15        /* 0.75 G 封顶 */
#define TICK_DEAD       0.03f     /* 点亮死区：怠速振动不点亮刻度 */
#define LABEL_R         180.0f    /* BRAKE / ACCEL 的字心半径（在刻度内圈以内） */

/*
 * 感知层状态字：放在地平线上方的空区（12 点那块保持设计原样的"空缺"）。
 * 位置 98..114 是算出来的：光带精灵高 56、以 HORIZON_VIS_Y=162 为中心，上沿正好 134，
 * 所以字底压在 114 就留了 20px 不碰光带；同时落在 horizon 脏带之外，
 * 只有文字真的变化时才重绘，不进每帧路径。
 */
#define TAG_Y           98        /* 标签顶边（montserrat_14，line_height 16） */
#define TAG_LETTER_SPACE 1        /* 字距，模仿设计稿里"技术标注"那种疏排 */

#define COL_BG      0x030305
#define COL_WHITE   0xF5F7FA
#define COL_TRAIL   0xB8C7D8
#define COL_BLOOM   0xD4E6FF   /* 设计稿 L6 局部扩散光晕 */
#define COL_FIL     0x9BB4D5   /* 设计稿 L4 外围细丝 */
#define COL_RED     0xFF2338
#define COL_HORIZON 0xFF1828
#define COL_TICK    0x6B6F76
#define COL_TICK_HI 0xB8C7D8
#define COL_TEXT    0x93A0AE
#define COL_METAL   0x2A2A2E
#define COL_AMBER   0xFFB01E   /* ACCEL / BRAKE 指示灯：仪表盘那种琥珀黄 */
/*
 * 指示灯阈值（G）：亮 0.04、灭 0.02 —— 迟滞 0.02 加 120ms 保持，
 * 免得路面细碎颠簸让字一直闪。0.04G 以下本来就不是"在给油/在刹车"。
 *
 * 但刹车和加速不能对称处理：
 *   - 刹车是安全反馈，必须即时，所以 BRAKE 仍是 0.04G 立刻亮；
 *   - 刹停那一下车身会点头再回弹，回弹在纵向加速度计上就是一个 +0.05~0.2G
 *     的正向尖峰（100~300ms）。按对称阈值，这个尖峰会被画成"在给油"，
 *     实车表现为"踩停的瞬间 ACCEL 亮了"。
 * 所以 ACCEL 多两道闸：要连续 0.2s、且距上一次制动满 0.6s。
 *
 * 阈值定在 0.035 而不是 0.06：实车 0.1.12 跑下来，静止起步（0.15~0.2G）能亮，
 * 但行驶中踩油门只有 0.05~0.1G，再被姿态融合衰减一截，0.06 就永远够不到，
 * 表现为"只有从零加速才亮"。回弹那种 0.2s 以内的尖峰由"连续时长"和
 * "制动后锁定"两道闸挡住，不靠抬高阈值。
 */
#define LBL_ON      0.040f
#define LBL_OFF     0.020f
#define LBL_HOLD_S  0.120f
#define LBL_ACCEL_ON   0.035f  /* 加速阈值：跟刹车同量级，抓得住行驶中的轻踩 */
#define LBL_ACCEL_RUN  0.200f  /* 连续超过阈值这么久才认：真实加速远长于回弹 */
#define LBL_ACCEL_LOCK 0.600f  /* 制动后这段时间内不认加速：回弹一定紧跟制动 */

#define BAND_MAX    14
/* 脏区的纵向对齐网格，必须等于 main.c 的 UI_FLUSH_LINES（= draw buffer 高度） */
#define BAND_Y_GRID 48

/* 外环六段：每区 60°、每段 30°，缝 30°（设计稿：12 点/6 点正落在缝里） */
#define SEG_HALF    15.0f
/*
 * 六段同步呼吸：一条升余弦包络（呼吸灯的标准曲线）驱动全部六段。
 * 周期 4s 是"安静但看得出在动"的节奏；幅度 120 让亮度走 70(底灰)..190，
 * 峰值与以前按加速度算出来的最高值一致，观感不会突变。
 */
#define SEG_BREATH_PERIOD 4.0f
#define SEG_BREATH_AMP    120.0f

/*
 * 虚线：周期与长度都定义在**世界深度 z** 上，而不是屏幕参数 u 上。
 *
 * 路面投影本来就是 y = HORIZON_Y + 202/z（road_cx 里 z = 1/u^2.2 就是这条），
 * 所以"等 Δz 放标线"才是真透视：越近越长、越近间隙越大，而且比值逐段放大。
 * 早先按等 Δu 放（= 等 Δ(1/z)），每段只是等比放大 1.3 倍，
 * 屏上长度 14/17/21 —— 看着就是"差不多长"。
 *
 * 设计稿的"6 虚拟长度单位"换算到 z：1 v ≈ 0.15 z，于是
 *   周期 P = 0.90 z（≈6 v），0G 时长 L = 0.42 z（≈2.8 v，占空 46.7%）。
 * 屏上结果（由近到远）：长度 41/15/8.0/4.9/3.3/2.4 px，间隙 27/12/7.1/4.6/3.2 px
 * —— 相邻两段比值 0.38..0.67，透视强度是原来的一倍以上。
 *
 * 槽位数仍是常数 9：z 从 DASH_Z_LO 起铺 9 个周期，屏上长度 < DASH_LEN_MIN 的不画
 * （最上面那一两个总是被这个门限吃掉），所以同时画 6~7 段，贴图次数和原来相当。
 */
#define DASH_P_Z      0.90f     /* 标线周期（世界深度单位） */
/* 占空比决定了"远端的空当有多宽"：屏上间隙 = K·(P-L)/((z+L)(z+P))，跟 L/P 直接挂钩。
 * 0.467 → 0.575 → 0.62 一路加：远端 dash:gap 从 1:1 到 1.6:1，远端的"节拍"才连得上。 */
#define DASH_DUTY0    0.62f
#define DASH_DUTY_MIN 0.25f
#define DASH_DUTY_MAX 0.82f
#define DASH_L_Z      (DASH_DUTY0 * DASH_P_Z)  /* 0G 时标线长度：必须跟着巡航占空比走，烘焙几何按它算 */
#define DASH_Z_LO     1.25f     /* 最近端：y≈309，正好在 ROAD_DRAW_BOT 之上 */
#define DASH_SLOTS    9         /* 槽位数：z 从 DASH_Z_LO 起铺 9 个周期 */
#define DASH_LEN_MIN  1.8f      /* 屏上长度小于这个不画（远端碎成一簇，来不及看清）：实际画 7~8 段 */
#define DASH_HZ       3.0f      /* 标线流过的频率（周期/秒）：近端约 350 px/s（2.1 时偏慢） */
/* 动态占空比的四个时间常数（s）：加速拉长 90 / 松开收回 200 / 刹车压短 100 / 回位 160 */
#define DASH_STRETCH_TAU 0.090f
#define DASH_RELEASE_TAU 0.200f
#define DASH_BRAKE_TAU   0.100f
#define DASH_RECOVER_TAU 0.160f

/*
 * 尺寸档按**屏上长度**取几何级数（公比 1.13）：相邻两档差 13%，切换看不出跳变。
 * 覆盖 1.8~68px：68 是满加速时近端那段的长度（占空 0.82 → 60px，留一档余量）。
 *
 * 精灵锚点放在**近端**（标线朝观察者的那一边）：近端 y 对 z 极其敏感
 * （dy/dz = -202/z²，近端 ≈-130 px/z），按深度分档会在 0.1 z 上差十几像素；
 * 把锚点直接放在投影算出的近端就没有位置误差，量化误差只落在"远端到近端"的
 * 长度上（×6.5% 以内：41px 那段 2.7px），而这一截基本都在可见下沿之外。
 */
#define DASH_SPR_N    31
#define DASH_LEN0     1.8f
#define DASH_LEN_R    1.13f
#define DASH_LEN_LN   0.1222176f        /* ln(1.13) */
#define DASH_TAIL_K   0.55f     /* 拖尾烘进精灵的长度 = 0.55×段长（≈0.5×间隙） */
static float s_len[DASH_SPR_N];         /* 每档对应的屏上长度（px） */


/* 虚线精灵：按透视投影生成的"沿车道内倾"梯形 + 上方拖尾，每个尺寸档左右各一张 */
typedef struct {
    lv_obj_t *canvas;
    int32_t w;
    int32_t h;
    int32_t ax;             /* 精灵内锚点：对应路面上的"近端 + 车道位置" */
    int32_t ay;
    int32_t y_core;         /* 精灵内"核心顶边"（拖尾/核心分界）的 y：拉伸只动它以上 */
} dash_spr_t;

/* 外环单段的点亮遮罩（屏上位置固定，贴图坐标即绝对坐标） */
typedef struct {
    lv_obj_t *canvas;
    int32_t w;
    int32_t h;
    int32_t ox;
    int32_t oy;
} seg_spr_t;

/*
 * 点亮刻度：每个刻度角一张独立的 ARGB 小图（不用 lv_obj，直接给 lv_image_dsc_t，
 * 省掉 72 个 LVGL 对象的内部 RAM）。运行期按点亮格数逐格贴上去。
 */
typedef struct {
    lv_image_dsc_t dsc;
    int32_t ox;
    int32_t oy;
} tick_spr_t;

/* ACCEL / BRAKE 指示灯精灵：[加速/刹车][暗/亮] */
typedef struct {
    lv_obj_t *canvas;
    int32_t w;
    int32_t h;
    int32_t ox;
    int32_t oy;
} lbl_spr_t;

static lv_obj_t *s_canvas = NULL;
static lv_obj_t *s_tag_label = NULL;
static char s_tag_text[24] = "466 FULL";   /* 只在文字真的变了才重绘 */
static lv_obj_t *s_g_label = NULL;
static lv_obj_t *s_static = NULL;       /* 静态层（隐藏的 canvas） */
static dash_spr_t s_spr[DASH_SPR_N][2]; /* [尺寸档][车道左/右] */
static seg_spr_t s_seg[6];
static lv_obj_t *s_glow = NULL;         /* 地平线动态增亮光带 */
static int32_t s_glow_ox = 0;
static int32_t s_glow_oy = 0;
static int32_t s_glow_w = 0;
static int32_t s_glow_h = 0;
static int32_t s_glow_hx = -100000;     /* 已烤进精灵的贴图中心（极小值 = 还没烤过） */
/* 车道标线外侧的放射细线：形状只随曲率变，按档重烤，运行期只贴一次图 */
static lv_obj_t *s_hair = NULL;
static int32_t s_hair_ox = 0;
static int32_t s_hair_oy = 0;
static float s_hair_c = 1e9f;           /* 已烤进精灵的 s_curve（1e9 = 还没烤过） */
static lbl_spr_t s_lbl[2][2];           /* [ACCEL/BRAKE][暗/亮] */
static int s_lbl_on = -1;               /* 当前点亮的那个：-1 无、0 ACCEL、1 BRAKE */
static float s_lbl_t = 0.0f;            /* 已经亮了多久（s），用于最短保持时间 */
static float s_acc_run = 0.0f;          /* s_ax 连续超过加速阈值的时长（s） */
static float s_brake_ago = 10.0f;       /* 距上一次制动多久（s）：初值当作"很久以前" */

static float s_t = 0.0f;
static float s_dash_ph = 0.0f;   /* 标线相位 [0,1)：1 = 整条虚线走过一个 DASH_P_Z */
static float s_duty = DASH_DUTY0; /* 当前占空比：加速拉长、刹车压短，一阶跟随 */
static float s_speed = 1.0f;
static bool s_imu_sim = false;  /* IMU 起不来：画面保持静止，不演"像在开车"的合成信号 */
static float s_ax = 0.0f;
static float s_ay = 0.0f;
static float s_yaw = 0.0f;      /* 横摆角速度（dps，右转为正）：驱动路面弯曲 */
static float s_curve = 0.0f;    /* 平滑后的转向量（-1..1）：驱动路面横向弯曲 */
static float s_blur = 0.0f;     /* 运动模糊量（-0.25..1）：加速 -> 标线拉伸 + 拖影变长变亮 */

static lv_opa_t s_seg_opa[6];
static lv_opa_t s_seg_target[6];

/* 四个动力方向的加速度（G）、点亮格数与已画的格数，每格 0.1G，最多 15 格 = 1.5G */
static float s_dir[4];
static int8_t s_tick_drawn[4];
static int8_t s_tick_ix[4][TICK_MAX_N];   /* [方向][第 j 格] -> 刻度角索引 */
static lv_area_t s_tick_box[4];           /* 各方向点亮区域的 bbox（标脏用） */
static tick_spr_t s_tspr[TICK_N];

static uint32_t s_bytes = 0;
static uint32_t s_draw_us = 0;
static uint32_t s_rects = 0;
static uint32_t s_el_us[4] = { 0 };
static uint32_t s_g_num_ms = 0;

static lv_area_t s_bands[BAND_MAX];
static int s_band_n = 0;

/* 六段弧的中心角（LVGL 角度：0=右/3点，90=下/6点，180=左/9点，270=上/12点）
 * 索引即设计稿编号 S1..S6：S1 左上、S2 右上、S3 右、S4 右下、S5 左下、S6 左 */
static const float SEG_MID[6] = { 240.0f, 300.0f, 0.0f, 60.0f, 120.0f, 180.0f };
static const lv_opa_t SEG_BASE = 70;

/* 四个负荷方向：0=纵向加速(上/270°) 1=纵向减速(下/90°) 2=向右加速(右/0°) 3=向左加速(左/180°) */
static const float DIR_ANG[4] = { 270.0f, 90.0f, 0.0f, 180.0f };

/* -------------------------------------------------------------------------- */
/*  基础绘制（只在预渲染时用，运行期不再调用）                                    */
/* -------------------------------------------------------------------------- */

static float snapf(float v)
{
    return floorf(v + 0.5f);
}

static void tri(lv_layer_t *layer, const float px[3], const float py[3],
                uint32_t color, lv_opa_t opa)
{
    lv_draw_triangle_dsc_t d;
    lv_draw_triangle_dsc_init(&d);
    d.color = lv_color_hex(color);
    d.opa = opa;
    for (int i = 0; i < 3; i++) {
        d.p[i].x = px[i];
        d.p[i].y = py[i];
    }
    lv_draw_triangle(layer, &d);
}

static void quad(lv_layer_t *layer, const float x[4], const float y[4],
                 uint32_t color, lv_opa_t opa)
{
    float px[3];
    float py[3];

    px[0] = x[0];
    px[1] = x[1];
    px[2] = x[2];
    py[0] = y[0];
    py[1] = y[1];
    py[2] = y[2];
    tri(layer, px, py, color, opa);

    px[0] = x[0];
    px[1] = x[2];
    px[2] = x[3];
    py[0] = y[0];
    py[1] = y[2];
    py[2] = y[3];
    tri(layer, px, py, color, opa);
}

static void seg(lv_layer_t *layer, float x1, float y1, float x2, float y2,
                uint32_t color, int32_t width, lv_opa_t opa)
{
    lv_draw_line_dsc_t d;
    lv_draw_line_dsc_init(&d);
    d.color = lv_color_hex(color);
    d.opa = opa;
    d.width = width;
    d.round_start = 1;
    d.round_end = 1;
    d.p1.x = x1;
    d.p1.y = y1;
    d.p2.x = x2;
    d.p2.y = y2;
    lv_draw_line(layer, &d);
}

static void disc(lv_layer_t *layer, float cx, float cy, float r,
                 uint32_t color, lv_opa_t opa)
{
    lv_draw_rect_dsc_t d;
    lv_draw_rect_dsc_init(&d);
    d.bg_color = lv_color_hex(color);
    d.bg_opa = opa;
    d.radius = LV_RADIUS_CIRCLE;
    lv_area_t a;
    a.x1 = (int32_t)(cx - r);
    a.y1 = (int32_t)(cy - r);
    a.x2 = (int32_t)(cx + r);
    a.y2 = (int32_t)(cy + r);
    lv_draw_rect(layer, &d, &a);
}

/* -------------------------------------------------------------------------- */
/*  手写抗锯齿光栅                                                              */
/* -------------------------------------------------------------------------- */

/*
 * 外环和地平线光带都不走 LVGL 的图元：
 *   - lv_draw_arc 跨 0° 时掩码方向会算反（0° 段整个消失，还多出一块黑区）；
 *   - 用四边形带拼环没有抗锯齿，3px 描边随光栅取整在 3/4px 之间跳，六段看着
 *     宽窄不一、像手绘。
 * 这里直接对画布缓冲按像素算覆盖率：环用"到圆心的距离 + 角度"做软边，
 * 光带用高斯解析式，一次算完颜色和透明度。
 */
typedef struct {
    uint8_t *buf;
    int32_t w;
    int32_t h;
    int32_t stride;
    bool argb;          /* true: ARGB8888（透明精灵）  false: RGB565（静态层） */
    bool a8;            /* true: 只有 alpha 的遮罩（颜色靠 recolor 给），优先于 argb */
} raster_t;

/* 颜色插值，t=0 取 c0，t=1 取 c1 */
static uint32_t rgb_mix(uint32_t c0, uint32_t c1, float t)
{
    const float r = (float)((c0 >> 16) & 0xFF) + ((float)((c1 >> 16) & 0xFF) - (float)((c0 >> 16) & 0xFF)) * t;
    const float g = (float)((c0 >> 8) & 0xFF) + ((float)((c1 >> 8) & 0xFF) - (float)((c0 >> 8) & 0xFF)) * t;
    const float b = (float)(c0 & 0xFF) + ((float)(c1 & 0xFF) - (float)(c0 & 0xFF)) * t;
    return ((uint32_t)(r + 0.5f) << 16) | ((uint32_t)(g + 0.5f) << 8) | (uint32_t)(b + 0.5f);
}

static void raster_blend(const raster_t *g, int32_t x, int32_t y, uint32_t rgb, float cov)
{
    if (cov <= 0.0f || x < 0 || y < 0 || x >= g->w || y >= g->h) {
        return;
    }
    if (cov > 1.0f) {
        cov = 1.0f;
    }
    const int a = (int)(cov * 255.0f + 0.5f);
    if (a <= 0) {
        return;
    }

    if (g->a8) {
        /*
         * A8 遮罩：只写一个字节。取 max 而不是覆盖 —— "加粗"是同一行字按 4 个
         * 亚像素偏移叠画出来的，覆盖会让最后一次采样决定边缘；取并集才是真正的
         * "笔画变粗"。暗态 opa=0.30 也靠这个保持住，不会被自己叠亮。
         */
        uint8_t *p = g->buf + (size_t)y * (size_t)g->stride + (size_t)x;
        if ((uint8_t)a > *p) {
            *p = (uint8_t)a;
        }
        return;
    }

    if (g->argb) {
        /* 精灵底色是全透明的 0，直接写覆盖率即可（每个像素只画一次） */
        uint8_t *p = g->buf + (size_t)y * (size_t)g->stride + (size_t)x * 4u;
        p[0] = (uint8_t)(rgb & 0xFF);           /* B */
        p[1] = (uint8_t)((rgb >> 8) & 0xFF);    /* G */
        p[2] = (uint8_t)((rgb >> 16) & 0xFF);   /* R */
        p[3] = (uint8_t)a;                      /* A */
        return;
    }

    uint16_t *q = (uint16_t *)(g->buf + (size_t)y * (size_t)g->stride) + x;
    const uint16_t d = *q;
    const int dr = ((d >> 11) & 0x1F) << 3;
    const int dg = ((d >> 5) & 0x3F) << 2;
    const int db = (d & 0x1F) << 3;
    const int ia = 255 - a;
    const int rr = (((int)((rgb >> 16) & 0xFF) * a) + dr * ia) / 255;
    const int rg = (((int)((rgb >> 8) & 0xFF) * a) + dg * ia) / 255;
    const int rb = (((int)(rgb & 0xFF) * a) + db * ia) / 255;
    *q = (uint16_t)(((rr >> 3) << 11) | ((rg >> 2) << 5) | (rb >> 3));
}

/* 抗锯齿环段：cov = 径向覆盖 × 角度覆盖 × 整体透明度 */
static void raster_arc(const raster_t *g, float cx, float cy, float r, float w,
                       float a0, float a1, uint32_t rgb, float opa)
{
    const float ri = r - w * 0.5f;
    const float ro = r + w * 0.5f;
    const float mid = (a0 + a1) * 0.5f;
    const float half = (a1 - a0) * 0.5f;

    int32_t y1 = (int32_t)floorf(cy - ro) - 1;
    int32_t y2 = (int32_t)ceilf(cy + ro) + 1;
    int32_t x1 = (int32_t)floorf(cx - ro) - 1;
    int32_t x2 = (int32_t)ceilf(cx + ro) + 1;
    if (y1 < 0) y1 = 0;
    if (x1 < 0) x1 = 0;
    if (y2 > g->h - 1) y2 = g->h - 1;
    if (x2 > g->w - 1) x2 = g->w - 1;

    for (int32_t y = y1; y <= y2; y++) {
        const float dy = (float)y + 0.5f - cy;
        for (int32_t x = x1; x <= x2; x++) {
            const float dx = (float)x + 0.5f - cx;
            const float d = sqrtf(dx * dx + dy * dy);
            float cov = LV_MIN(ro + 0.5f - d, d - ri + 0.5f);
            if (cov <= 0.0f) {
                continue;
            }
            if (cov > 1.0f) {
                cov = 1.0f;
            }

            float ang = atan2f(dy, dx) * 57.2957795f - mid;
            if (ang > 180.0f) {
                ang -= 360.0f;
            } else if (ang < -180.0f) {
                ang += 360.0f;
            }
            float ca = half + 0.5f - fabsf(ang);
            if (ca <= 0.0f) {
                continue;
            }
            if (ca > 1.0f) {
                ca = 1.0f;
            }

            raster_blend(g, x, y, rgb, cov * ca * opa);
        }
    }
}

/*
 * 抗锯齿刻度：以 (rm, ang) 为中心的径向短条，径向 u、切向 v 两个方向都做软边。
 * 设计稿的刻度是方头的，所以不做圆头。
 */
static void raster_tick(const raster_t *g, float cx, float cy, float ang,
                        float r_in, float r_out, float half_w, uint32_t rgb,
                        float opa)
{
    const float a = ang * 0.01745329f;
    const float ca = cosf(a);
    const float sa = sinf(a);
    const float rm = (r_in + r_out) * 0.5f;
    const float half_len = (r_out - r_in) * 0.5f;

    const float px = cx + ca * rm;
    const float py = cy + sa * rm;
    const float ext = half_len + half_w + 2.0f;

    int32_t x1 = (int32_t)floorf(px - ext);
    int32_t x2 = (int32_t)ceilf(px + ext);
    int32_t y1 = (int32_t)floorf(py - ext);
    int32_t y2 = (int32_t)ceilf(py + ext);
    if (x1 < 0) x1 = 0;
    if (y1 < 0) y1 = 0;
    if (x2 > g->w - 1) x2 = g->w - 1;
    if (y2 > g->h - 1) y2 = g->h - 1;

    for (int32_t y = y1; y <= y2; y++) {
        const float dy = (float)y + 0.5f - py;
        for (int32_t x = x1; x <= x2; x++) {
            const float dx = (float)x + 0.5f - px;
            const float u = dx * ca + dy * sa;
            const float v = dy * ca - dx * sa;
            const float cov = LV_MIN(half_len + 0.5f - fabsf(u),
                                     half_w + 0.5f - fabsf(v));
            if (cov <= 0.0f) {
                continue;
            }
            raster_blend(g, x, y, rgb, cov * opa);
        }
    }
}

/*
 * 地平线光带：一条白热细丝 + 外侧红色光雾。
 *
 * 早先是"两个方向各自高斯"——横向 exp(-dx²/2σ²)、纵向 exp(-dy²/2σ²)，乘起来
 * 就是标准椭圆：两端是圆弧，横向越往外越淡但一直有厚度，看着像个发光橄榄球。
 * 现在改成"梭形"：
 *   · 横向是幂函数 taper（白色细丝 (1-t)^0.55、光雾 (1-th)^1.55），
 *     t→1 时斜率发散，两侧收成尖角，不是圆头；
 *   · 纵向半高逐列变化（细丝 2.4→1.0px，光雾 15→4px），越靠尖端越薄，
 *     所以光带的两头是"一根线"而不是"一团雾"；
 *   · 再加一层以屏幕中心为心的径向淡出（r 176..194），光带在刻度内圈之前收干净，
 *     不会糊到刻度环和外部红色段上；也因为这层收边，横向半长才敢从 150 放到 186。
 *
 * 仍然可分离：横向 taper（每列两次 powf）只依赖精灵内坐标，预渲染时算一次；
 * 每像素只有乘加，不用 expf（早先每像素 3 次 expf，烤一档 30ms，fps 从 30 掉到 15）。
 */
static float s_glow_lat_h[GLOW_W_MAX];   /* 光雾的横向 taper */
static float s_glow_lat_c[GLOW_W_MAX];   /* 白热细丝的横向 taper */
static float s_glow_inv_h[GLOW_W_MAX];   /* 光雾纵向半高的倒数平方（逐列） */
static float s_glow_inv_c[GLOW_W_MAX];
static float s_glow_xsq[GLOW_W_MAX];     /* 列到盘心的横向距离平方（径向淡出） */
static uint32_t s_glow_pal[65];          /* 红 -> 白 的 64 级色表 */
static bool s_glow_pal_ok = false;

/* 横向/纵向形状只跟列号有关，与贴图位置无关：一次算好，之后每次重烤只算 xsq */
static void glow_tapers(void)
{
    if (!s_glow_pal_ok) {
        for (int i = 0; i <= 64; i++) {
            s_glow_pal[i] = rgb_mix(COL_HORIZON, COL_WHITE, (float)i / 64.0f);
        }
        s_glow_pal_ok = true;
    }

    const float wl = (float)GLOW_W_MAX * 0.5f;
    for (int32_t x = 0; x < GLOW_W_MAX; x++) {
        const float dx = (float)x + 0.5f - wl;
        const float t = fabsf(dx) / GLOW_HALF_W;
        if (t >= 1.0f) {
            s_glow_lat_h[x] = 0.0f;
            s_glow_lat_c[x] = 0.0f;
            s_glow_inv_c[x] = 0.0f;
            s_glow_inv_h[x] = 0.0f;
            continue;
        }
        /* 白色细丝铺满半长；光雾只铺到 72%，所以两头只剩一根线 */
        s_glow_lat_c[x] = powf(1.0f - t, 0.55f);
        const float th = t * (1.0f / 0.72f);
        s_glow_lat_h[x] = th < 1.0f ? powf(1.0f - th, 1.55f) : 0.0f;

        const float ry_c = 2.4f * (1.0f - 0.58f * t);
        const float ry_h = 15.0f * (1.0f - 0.74f * t);
        s_glow_inv_c[x] = 1.0f / (ry_c * ry_c);
        s_glow_inv_h[x] = 1.0f / (ry_h * ry_h);
    }
}

static void glow_field(uint8_t *buf, int32_t stride, int32_t w, int32_t h)
{
    const float kr = 1.0f / (GLOW_R_OUT * GLOW_R_OUT - GLOW_R_IN * GLOW_R_IN);
    const float r2_out = GLOW_R_OUT * GLOW_R_OUT;
    const float hl = (float)h * 0.5f;

    /* 径向淡出用绝对屏幕坐标，所以每列只有这一项要按本帧的 s_glow_ox 重算 */
    for (int32_t x = 0; x < w; x++) {
        const float xs = (float)(x + s_glow_ox) + 0.5f;
        const float xd = xs - CX;
        s_glow_xsq[x] = xd * xd;
    }

    for (int32_t y = 0; y < h; y++) {
        const float ys = (float)(y + s_glow_oy) + 0.5f;
        const float dy = (float)y + 0.5f - hl;
        const float dy2 = dy * dy;
        const float yc = ys - CY;
        const float ysq = yc * yc;
        uint8_t *o = buf + (size_t)y * (size_t)stride;

        for (int32_t x = 0; x < w; x++) {
            uint8_t *p = o + (size_t)x * 4u;
            float a = 0.0f;
            float ac = 0.0f;

            if (s_glow_lat_c[x] > 0.0f || s_glow_lat_h[x] > 0.0f) {
                /* 纵向 (1 - (dy/ry)²)²：中心平顶、边缘平滑收到 0，比高斯更"实" */
                const float sc = 1.0f - dy2 * s_glow_inv_c[x];
                ac = sc > 0.0f ? sc * sc * s_glow_lat_c[x] : 0.0f;
                const float sh = 1.0f - dy2 * s_glow_inv_h[x];
                const float ah = sh > 0.0f ? sh * sh * s_glow_lat_h[x] : 0.0f;
                a = ac + ah * (1.0f - ac);

                if (a >= 0.004f) {
                    float rf = (r2_out - (ysq + s_glow_xsq[x])) * kr;
                    if (rf <= 0.0f) {
                        a = 0.0f;
                    } else {
                        if (rf > 1.0f) {
                            rf = 1.0f;
                        }
                        a *= rf;
                        if (a < 0.004f) {
                            a = 0.0f;
                        }
                    }
                } else {
                    a = 0.0f;
                }
            }

            /*
             * alpha 为 0 的像素显式清零：贴图只贴不透明像素，残留的旧值会
             * 在精灵平移后变成一道道断掉的残光。
             */
            if (a <= 0.0f) {
                p[3] = 0;
                continue;
            }

            /*
             * 白度取"核心的绝对值"而不是核心占比：占比会让两端的细丝也变白
             * （那里光雾已经没了，占比恒等于 1），屏幕上就是一条白色划痕。
             * ac⁷ 对应横向 (1-t)^3.85：白热只占中间约 45%（±80px），
             * 再往外就是橙红 -> 暗红，正好是设计稿那种"白心红尾"。
             */
            const float ac2 = ac * ac;
            float w = ac2 * ac2 * ac2 * ac * 3.2f;
            if (w > 1.0f) {
                w = 1.0f;
            }
            const uint32_t c = s_glow_pal[(int)(w * 64.0f)];
            p[0] = (uint8_t)(c & 0xFF);
            p[1] = (uint8_t)((c >> 8) & 0xFF);
            p[2] = (uint8_t)((c >> 16) & 0xFF);
            p[3] = (uint8_t)(a * 255.0f + 0.5f);
        }
    }
}

/* -------------------------------------------------------------------------- */
/*  预渲染资源                                                                  */
/* -------------------------------------------------------------------------- */

/*
 * 圆弧上的文字（BRAKE / ACCEL）要"沿着圆弧方向"排，而 lv_draw_label 只能横排。
 * 做法：先用 LVGL 把一行字画进一张小的 ARGB 透明图，再按 2x2 双线性把 alpha
 * 反向映射到静态层的目标像素上 —— 字形颜色是单色的，所以只插值 alpha，
 * 不会出现"透明像素带黑边"的脏边。
 */
static const lv_image_dsc_t *text_bitmap(const char *txt, const lv_font_t *font,
                                         uint32_t rgb, int32_t *ow, int32_t *oh)
{
    lv_point_t sz;
    lv_text_get_size(&sz, txt, font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    if (sz.x < 1 || sz.y < 1) {
        return NULL;
    }

    lv_obj_t *c = lv_canvas_create(lv_screen_active());
    lv_obj_add_flag(c, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_pos(c, 0, 0);
    lv_obj_set_size(c, sz.x, sz.y);

    void *buf = heap_caps_malloc((size_t)sz.x * (size_t)sz.y * 4u, MALLOC_CAP_SPIRAM);
    if (buf == NULL) {
        lv_obj_delete(c);
        return NULL;
    }
    memset(buf, 0, (size_t)sz.x * (size_t)sz.y * 4u);
    lv_canvas_set_buffer(c, buf, sz.x, sz.y, LV_COLOR_FORMAT_ARGB8888);

    lv_layer_t l;
    lv_canvas_init_layer(c, &l);

    lv_draw_label_dsc_t d;
    lv_draw_label_dsc_init(&d);
    d.color = lv_color_hex(rgb);
    d.font = font;
    d.opa = LV_OPA_COVER;
    d.align = LV_TEXT_ALIGN_CENTER;
    d.text = txt;
    d.text_local = 0;

    lv_area_t a;
    a.x1 = 0;
    a.y1 = 0;
    a.x2 = sz.x - 1;
    a.y2 = sz.y - 1;
    lv_draw_label(&l, &d, &a);
    lv_canvas_finish_layer(c, &l);

    /* canvas 保持隐藏常驻，缓冲跟着它一起有效；预渲染阶段只调两次，不做回收 */
    *ow = sz.x;
    *oh = sz.y;
    return lv_canvas_get_image(c);
}

/* 源图 alpha 的 2x2 双线性采样（u/v 为像素坐标，像素中心在整数+0.5 处） */
static float alpha_bilin(const uint8_t *buf, int32_t w, int32_t h, float u, float v)
{
    if (u < -1.0f || v < -1.0f || u > (float)w + 1.0f || v > (float)h + 1.0f) {
        return 0.0f;
    }
    const int32_t x0 = (int32_t)floorf(u - 0.5f);
    const int32_t y0 = (int32_t)floorf(v - 0.5f);
    const float fx = (u - 0.5f) - (float)x0;
    const float fy = (v - 0.5f) - (float)y0;

    float acc = 0.0f;
    for (int j = 0; j < 2; j++) {
        for (int i = 0; i < 2; i++) {
            const float wgt = (i ? fx : 1.0f - fx) * (j ? fy : 1.0f - fy);
            if (wgt <= 0.0f) {
                continue;
            }
            const int32_t xx = x0 + i;
            const int32_t yy = y0 + j;
            if (xx < 0 || yy < 0 || xx >= w || yy >= h) {
                continue;
            }
            acc += wgt * (float)buf[((size_t)yy * (size_t)w + (size_t)xx) * 4u + 3u];
        }
    }
    return acc / 255.0f;
}

/*
 * 把一张预渲染的文字位图按 (ang, r) 摆在环内侧，tilt 是相对水平线的顺时针倾斜角。
 * (ox, oy) 是目标缓冲的屏幕原点：这样同一段排版代码既能画进整屏静态层，
 * 也能画进一张只包住这几个字的小精灵。
 */
static void stamp_img(const raster_t *g, const uint8_t *src, int32_t tw, int32_t th,
                      float ang, float r, float tilt, uint32_t rgb, float opa,
                      float ox, float oy)
{
    const float hw = (float)tw * 0.5f;
    const float hh = (float)th * 0.5f;
    const float aa = ang * 0.01745329f;
    const float xc = CX + cosf(aa) * r - ox;
    const float yc = CY + sinf(aa) * r - oy;
    const float tr = tilt * 0.01745329f;
    const float ct = cosf(tr);
    const float st = sinf(tr);
    const float rad = sqrtf(hw * hw + hh * hh) + 2.0f;

    int32_t x1 = (int32_t)floorf(xc - rad);
    int32_t y1 = (int32_t)floorf(yc - rad);
    int32_t x2 = (int32_t)ceilf(xc + rad);
    int32_t y2 = (int32_t)ceilf(yc + rad);
    if (x1 < 0) x1 = 0;
    if (y1 < 0) y1 = 0;
    if (x2 > g->w - 1) x2 = g->w - 1;
    if (y2 > g->h - 1) y2 = g->h - 1;

    for (int32_t y = y1; y <= y2; y++) {
        const float dy = (float)y + 0.5f - yc;
        for (int32_t x = x1; x <= x2; x++) {
            const float dx = (float)x + 0.5f - xc;
            const float su = dx * ct + dy * st + hw;
            const float sv = -dx * st + dy * ct + hh;
            const float cov = alpha_bilin(src, tw, th, su, sv);
            if (cov <= 0.004f) {
                continue;
            }
            raster_blend(g, x, y, rgb, cov * opa);
        }
    }
}

/* 六段外环 + 仪表盘：环走手写光栅，十字线/基准点仍走 LVGL（有圆头端点） */
static void prerender_dial(const raster_t *g, lv_layer_t *layer)
{
    for (int i = 0; i < 6; i++) {
        raster_arc(g, CX, CY, RING_R, RING_W, SEG_MID[i] - SEG_HALF,
                   SEG_MID[i] + SEG_HALF, COL_RED, (float)SEG_BASE / 255.0f);
    }

    /*
     * 72 格刻度（5° 一格，每 30° 一根主刻度）：
     * 静态底一律暗灰，主刻度只是更长、稍亮；点亮的刻度是运行期贴上去的红条，
     * 所以这里不需要为"点亮"预留任何东西。
     */
    for (int i = 0; i < TICK_N; i++) {
        const float ang = (float)i * TICK_STEP;
        const bool major = (i % TICK_MAJOR_EVERY) == 0;
        raster_tick(g, CX, CY, ang,
                    major ? TICK_RIN_MAJOR : TICK_RIN_MINOR, TICK_R_OUT,
                    (major ? TICK_W_MAJOR : TICK_W_MINOR) * 0.5f,
                    major ? COL_TICK_HI : COL_TICK,
                    major ? 0.95f : 0.75f);
    }

    raster_arc(g, CX, GAUGE_Y, GAUGE_R, 2.0f, 0.0f, 360.0f, COL_TICK, 90.0f / 255.0f);

    seg(layer, CX - GAUGE_R + 6.0f, GAUGE_Y, CX + GAUGE_R - 6.0f, GAUGE_Y,
        COL_METAL, 1, 200);
    seg(layer, CX, GAUGE_Y - GAUGE_R + 6.0f, CX, GAUGE_Y + GAUGE_R - 6.0f,
        COL_METAL, 1, 200);
    /* 中心基准点 */
    disc(layer, CX, GAUGE_Y, 2.0f, COL_TICK, 160);

    /*
     * ACCEL / BRAKE 两个指示灯不在静态层里画：它们是"状态指示"，随纵向加速度
     * 亮/暗切换，所以做成 4 张预渲染精灵（两侧 × 亮/暗），运行期按状态贴图。
     * 见 prerender_lbl()。
     */
}

/*
 * 每段外环的"点亮遮罩"：把该段环画进一张只包住自己的 ARGB 图，
 * 运行期按需 blit 并调 d.opa 表达亮度，省掉每帧重画弧的光栅化。
 */
static bool prerender_seg(seg_spr_t *s, int i)
{
    const float a0 = SEG_MID[i] - SEG_HALF;
    const float a1 = SEG_MID[i] + SEG_HALF;
    const float ro = RING_R + RING_W * 0.5f + 1.0f;

    float minx = 1e9f;
    float maxx = -1e9f;
    float miny = 1e9f;
    float maxy = -1e9f;
    for (int k = 0; k <= 32; k++) {
        const float a = (a0 + (a1 - a0) * (float)k / 32.0f) * 0.01745329f;
        const float x = CX + cosf(a) * ro;
        const float y = CY + sinf(a) * ro;
        minx = LV_MIN(minx, x);
        maxx = LV_MAX(maxx, x);
        miny = LV_MIN(miny, y);
        maxy = LV_MAX(maxy, y);
    }

    const int32_t ox = (int32_t)floorf(minx);
    const int32_t oy = (int32_t)floorf(miny);
    const int32_t w = (int32_t)ceilf(maxx) - ox + 1;
    const int32_t h = (int32_t)ceilf(maxy) - oy + 1;
    if (w < 2 || h < 2) {
        return false;
    }

    lv_obj_t *c = lv_canvas_create(lv_screen_active());
    lv_obj_add_flag(c, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_pos(c, 0, 0);
    lv_obj_set_size(c, w, h);

    void *buf = heap_caps_malloc((size_t)w * (size_t)h * 4u, MALLOC_CAP_SPIRAM);
    if (buf == NULL) {
        lv_obj_delete(c);
        return false;
    }
    memset(buf, 0, (size_t)w * (size_t)h * 4u);
    lv_canvas_set_buffer(c, buf, w, h, LV_COLOR_FORMAT_ARGB8888);

    const lv_image_dsc_t *img = lv_canvas_get_image(c);
    raster_t g = {
        .buf = (uint8_t *)img->data, .w = w, .h = h,
        .stride = (int32_t)img->header.stride, .argb = true
    };
    raster_arc(&g, CX - (float)ox, CY - (float)oy, RING_R, RING_W, a0, a1,
               COL_RED, 1.0f);

    s->canvas = c;
    s->w = w;
    s->h = h;
    s->ox = ox;
    s->oy = oy;
    return true;
}

static float road_y(float u);
static float road_off(float u);
static float road_cx(float u);
static float road_cx_y(float y);        /* 由屏幕 y 直接算中心线 x（光斑/虚线段都用它） */

/*
 * 深度 z -> 屏幕参数 u。road_y/road_off/road_cx 三个函数都建立在 u 上
 * （u^2.2 = 1/z），所以按 z 排标线之后要换回 u 才能用它们；屏幕纵向位置
 * 不需要换：y(z) = HORIZON_Y + (ROAD_BOT - HORIZON_Y)/z，一次除法。
 */
static float dash_uz(float z)
{
    return powf(z, -0.45454545f);       /* -1/2.2 */
}

/*
 * 反解：屏上长度为 len 的那一段，它的近端在哪个深度。
 *   len(z) = K·L / (z·(z+L))     （K = ROAD_BOT - HORIZON_Y）
 * 解 z² + L·z - K·L/len = 0。烘焙时用它把"尺寸档的屏上长度"翻回几何；
 * 运行期完全不用（运行期是从 z 正算长度）。
 */
static float dash_z_for_len(float len)
{
    const float q = (ROAD_BOT - HORIZON_Y) * DASH_L_Z / len;
    return 0.5f * (sqrtf(DASH_L_Z * DASH_L_Z + 4.0f * q) - DASH_L_Z);
}

/*
 * 一个"点亮刻度"精灵：红色短条，尺寸取决于这一格是主刻度还是次刻度
 * （长度、宽度都比灰刻度各长一点点，正好盖住它）。位置就是这个刻度的角度。
 * 直接写 lv_image_dsc_t，不建 lv_obj —— 72 张图建 72 个对象太浪费内部 RAM。
 */
static bool prerender_tick_spr(tick_spr_t *s, int i)
{
    const bool major = (i % TICK_MAJOR_EVERY) == 0;
    const float r_in = major ? TICK_RIN_LIT_MAJOR : TICK_RIN_LIT_MINOR;
    const float w_lit = major ? TICK_W_LIT_MAJOR : TICK_W_LIT_MINOR;

    const float ang = (float)i * TICK_STEP;
    const float a = ang * 0.01745329f;
    const float ca = cosf(a);
    const float sa = sinf(a);
    const float rm = (r_in + TICK_ROUT_LIT) * 0.5f;
    const float hl = (TICK_ROUT_LIT - r_in) * 0.5f;
    const float hw = w_lit * 0.5f;

    const float px = CX + ca * rm;
    const float py = CY + sa * rm;

    float minx = 1e9f;
    float maxx = -1e9f;
    float miny = 1e9f;
    float maxy = -1e9f;
    for (int k = 0; k < 4; k++) {
        const float su = (k & 1) ? hl : -hl;
        const float sv = (k & 2) ? hw : -hw;
        const float x = px + ca * su - sa * sv;
        const float y = py + sa * su + ca * sv;
        minx = LV_MIN(minx, x);
        maxx = LV_MAX(maxx, x);
        miny = LV_MIN(miny, y);
        maxy = LV_MAX(maxy, y);
    }

    const int32_t ox = (int32_t)floorf(minx) - 1;
    const int32_t oy = (int32_t)floorf(miny) - 1;
    const int32_t w = (int32_t)ceilf(maxx) + 2 - ox;
    const int32_t h = (int32_t)ceilf(maxy) + 2 - oy;

    const size_t bytes = (size_t)w * (size_t)h * 4u;
    uint8_t *buf = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM);
    if (buf == NULL) {
        return false;
    }
    memset(buf, 0, bytes);

    memset(&s->dsc, 0, sizeof(s->dsc));
    s->dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    s->dsc.header.cf = LV_COLOR_FORMAT_ARGB8888;
    s->dsc.header.w = (uint32_t)w;
    s->dsc.header.h = (uint32_t)h;
    s->dsc.header.stride = (uint32_t)(w * 4);
    s->dsc.data_size = (uint32_t)bytes;
    s->dsc.data = buf;

    raster_t g = { .buf = buf, .w = w, .h = h, .stride = w * 4, .argb = true };
    raster_tick(&g, CX - (float)ox, CY - (float)oy, ang, r_in,
                TICK_ROUT_LIT, hw, COL_RED, 1.0f);

    s->ox = ox;
    s->oy = oy;
    return true;
}

/*
 * 每格按"由中心向两侧对称铺开"排：0、-5°、+5°、-10°、+10°……
 * 点亮格数 = 强度，点亮位置 = 方向。
 */
static void tick_map_build(void)
{
    for (int d = 0; d < 4; d++) {
        for (int j = 0; j < TICK_MAX_N; j++) {
            const int side = (j & 1) ? -1 : 1;
            const int stepn = (j + 1) / 2;
            float a = DIR_ANG[d] + (float)(side * stepn) * TICK_STEP;
            while (a < 0.0f) {
                a += 360.0f;
            }
            while (a >= 360.0f) {
                a -= 360.0f;
            }
            s_tick_ix[d][j] = (int8_t)((int)(a / TICK_STEP + 0.5f) % TICK_N);
        }
    }
}

/* 每个方向的固定标脏框：盖住该方向 15 格里最外的那几格，运行期只在格数变化时用 */
static void tick_boxes_build(void)
{
    for (int d = 0; d < 4; d++) {
        lv_area_t *b = &s_tick_box[d];
        b->x1 = SCREEN;
        b->y1 = SCREEN;
        b->x2 = -1;
        b->y2 = -1;
        for (int j = 0; j < TICK_MAX_N; j++) {
            const tick_spr_t *t = &s_tspr[s_tick_ix[d][j]];
            const int32_t w = (int32_t)t->dsc.header.w;
            const int32_t h = (int32_t)t->dsc.header.h;
            b->x1 = LV_MIN(b->x1, t->ox);
            b->y1 = LV_MIN(b->y1, t->oy);
            b->x2 = LV_MAX(b->x2, t->ox + w - 1);
            b->y2 = LV_MAX(b->y2, t->oy + h - 1);
        }
        b->x1 -= 1;
        b->y1 -= 1;
        b->x2 += 1;
        b->y2 += 1;
    }
}

/* ARGB8888 上的 src-over 混合（只有光晕用得到，预渲染期跑） */
static void argb_over(uint8_t *p, uint32_t rgb, int sa)
{
    const int da = p[3];
    const int ia = 255 - sa;
    const int dw = (da * ia) / 255;
    const int oa = sa + dw;
    if (oa <= 0) {
        return;
    }
    p[0] = (uint8_t)((((rgb & 0xFF) * sa) + p[0] * dw) / oa);
    p[1] = (uint8_t)(((((rgb >> 8) & 0xFF) * sa) + p[1] * dw) / oa);
    p[2] = (uint8_t)(((((rgb >> 16) & 0xFF) * sa) + p[2] * dw) / oa);
    p[3] = (uint8_t)oa;
}

/*
 * L6 局部扩散光晕：核心四边形外侧 r 像素内按 (1-d/r)² 叠一层冷白，柔化高亮边缘。
 * 只加外侧（内侧被核心盖住，加了也白加）。注意 raster_blend() 的 argb 分支是
 * "覆盖写"，直接拿它来画会把底下已经烘好的拖尾刷成光晕色，所以这里自己混合。
 * 顶点按 左上→右上→右下→左下 顺时针排，外法线 = (ey, -ex)。
 */
static void dash_bloom(uint8_t *buf, int32_t w, int32_t h, int32_t stride,
                       const float cx[4], const float cy[4], float r, float peak)
{
    float minx = cx[0];
    float maxx = cx[0];
    float miny = cy[0];
    float maxy = cy[0];
    for (int i = 1; i < 4; i++) {
        minx = LV_MIN(minx, cx[i]);
        maxx = LV_MAX(maxx, cx[i]);
        miny = LV_MIN(miny, cy[i]);
        maxy = LV_MAX(maxy, cy[i]);
    }

    int32_t x1 = (int32_t)floorf(minx - r);
    int32_t y1 = (int32_t)floorf(miny - r);
    int32_t x2 = (int32_t)ceilf(maxx + r);
    int32_t y2 = (int32_t)ceilf(maxy + r);
    if (x1 < 0) {
        x1 = 0;
    }
    if (y1 < 0) {
        y1 = 0;
    }
    if (x2 > w - 1) {
        x2 = w - 1;
    }
    if (y2 > h - 1) {
        y2 = h - 1;
    }

    for (int32_t y = y1; y <= y2; y++) {
        const float py = (float)y + 0.5f;
        for (int32_t x = x1; x <= x2; x++) {
            const float px = (float)x + 0.5f;
            float d = -1e9f;
            for (int e = 0; e < 4; e++) {
                const int e2 = (e + 1) & 3;
                const float ex = cx[e2] - cx[e];
                const float ey = cy[e2] - cy[e];
                const float el = sqrtf(ex * ex + ey * ey);
                if (el < 0.01f) {
                    continue;
                }
                const float dd = ((px - cx[e]) * ey - (py - cy[e]) * ex) / el;
                d = LV_MAX(d, dd);
            }
            if (d < 0.0f || d > r) {
                continue;
            }
            const float k = 1.0f - d / r;
            const int a = (int)(peak * 255.0f * k * k + 0.5f);
            if (a <= 0) {
                continue;
            }
            argb_over(buf + (size_t)y * (size_t)stride + (size_t)x * 4u, COL_BLOOM, a);
        }
    }
}

/*
 * 一条虚线精灵：四角由透视投影算出（沿车道线内倾、近大远小），
 * 下方的拖尾按"运动模糊"用逐段渐变的四边形带烘焙进同一张图。
 *
 * 几何完全由这一档的屏上长度反解出来：先用 dash_z_for_len() 求出近端深度 zn
 * （长度按 0G 的 DASH_L_Z），再按 zn / zn+DASH_L_Z 投影四角。锚点放在近端，
 * 运行期贴到"当前近端"的投影位置 —— 位置本身没有量化误差，误差只剩段长 6.5%。
 */
static bool prerender_dash(dash_spr_t *s, int k, int sd)
{
    const float zn = dash_z_for_len(s_len[k]);
    const float u1 = dash_uz(zn);                   /* 近端（屏幕下方） */
    const float u0 = dash_uz(zn + DASH_L_Z);        /* 远端（屏幕上方） */
    /*
     * 宽度跟着段长一起收窄（0.034 而不是 0.048）：段短了还保持原宽，
     * 近端就是 22×11 的方块而不是"窄长条"。这里让段长/宽稳定在 2:1 左右。
     * 常数项 1.2 是远端的下限，小于它整条线会被抗锯齿吃掉。
     */
    const float hw = 0.034f * road_off(u1) + 1.2f;

    const float xa = CX + (float)sd * road_off(u0);
    const float xb = CX + (float)sd * road_off(u1);
    const float ya = road_y(u0);
    const float yb = road_y(u1);

    float xs[4];
    float ys[4];
    xs[0] = xa - hw;
    ys[0] = ya;
    xs[1] = xa + hw;
    ys[1] = ya;
    xs[2] = xb + hw;
    ys[2] = yb;
    xs[3] = xb - hw;
    ys[3] = yb;

    /*
     * 拖尾朝"用户方向"（屏幕下方）拉长：标线块本身朝观察者冲过来，光迹就拖在
     * 它身后靠观察者这一侧。方向取标线自身的轴（ya→yb），不是屏幕中心。
     *
     * 长度按段长取（0.55×段长）：透视里间隙恒等于段长的 (P-L)/L ≈ 1.14 倍，
     * 所以 0.55×段长 差不多就是"半格间隙"—— 拖尾最多吃掉一半间隙，
     * 不会把两条标线连成一条。运行期还会按当前间隙再压一次（加速时间隙变窄）。
     * 绝对上限 TAIL_MAX_PX 兜住近端：超出 ROAD_DRAW_BOT 的部分由 blit_dash 裁掉。
     */
    float tail = (yb - ya) * DASH_TAIL_K;
    if (tail > TAIL_MAX_PX) {
        tail = TAIL_MAX_PX;
    }

    float tx = xb - xa;                 /* 近端方向：屏幕下方 */
    float ty = yb - ya;
    const float tl = sqrtf(tx * tx + ty * ty);
    tx = tl > 0.001f ? tx / tl : 0.0f;
    ty = tl > 0.001f ? ty / tl : 1.0f;

    /* L4 细丝：核心底边两侧各一条，和轴平行，比拖尾再长 15% */
    const float fil_len = tail * 1.15f;
    const float fnx = -ty;
    const float fny = tx;
    const float fil_off = hw * 1.35f;

    const float pad = 3.0f;           /* 给光晕留位，也兜住抗锯齿 */
    float minx = xs[0];
    float maxx = xs[0];
    float miny = ys[0];
    float maxy = ys[0];
    for (int i = 1; i < 4; i++) {
        minx = LV_MIN(minx, xs[i]);
        maxx = LV_MAX(maxx, xs[i]);
        miny = LV_MIN(miny, ys[i]);
        maxy = LV_MAX(maxy, ys[i]);
    }
    /* 拖尾末端（收到 45% 宽）和两条细丝的末端都要算进包围盒 */
    {
        const float tt_hw = hw * 0.45f;
        const float ttx = xb + tx * tail;
        const float tty = yb + ty * tail;
        minx = LV_MIN(minx, ttx - tt_hw);
        maxx = LV_MAX(maxx, ttx + tt_hw);
        miny = LV_MIN(miny, tty);
        maxy = LV_MAX(maxy, tty);
        for (int sd2 = -1; sd2 <= 1; sd2 += 2) {
            const float fx = xb + (float)sd2 * fnx * fil_off + tx * fil_len;
            const float fy = yb + (float)sd2 * fny * fil_off + ty * fil_len;
            minx = LV_MIN(minx, fx);
            maxx = LV_MAX(maxx, fx);
            miny = LV_MIN(miny, fy);
            maxy = LV_MAX(maxy, fy);
        }
    }

    const int32_t ox = (int32_t)floorf(minx - pad);
    const int32_t oy = (int32_t)floorf(miny - pad);
    const int32_t w = (int32_t)ceilf(maxx + pad) - ox + 1;
    const int32_t h = (int32_t)ceilf(maxy + pad) - oy + 1;
    if (w < 2 || h < 2) {
        return false;
    }

    lv_obj_t *c = lv_canvas_create(lv_screen_active());
    lv_obj_add_flag(c, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_pos(c, 0, 0);
    lv_obj_set_size(c, w, h);

    void *buf = heap_caps_malloc((size_t)w * (size_t)h * 4u, MALLOC_CAP_SPIRAM);
    if (buf == NULL) {
        lv_obj_delete(c);
        return false;
    }
    /*
     * 透明底必须靠 memset 归零。lv_canvas_fill_bg(..., LV_OPA_TRANSP) 只是
     * "画一层全透明矩形"，draw_rect 遇到 opa <= LV_OPA_MIN 直接返回，缓冲区
     * 一个字节都不改 —— 精灵四角就会带着未初始化像素。
     */
    memset(buf, 0, (size_t)w * (size_t)h * 4u);
    lv_canvas_set_buffer(c, buf, w, h, LV_COLOR_FORMAT_ARGB8888);

    float lx[4];
    float ly[4];
    for (int i = 0; i < 4; i++) {
        lx[i] = xs[i] - (float)ox;
        ly[i] = ys[i] - (float)oy;
    }

    lv_layer_t l;
    lv_canvas_init_layer(c, &l);

    /*
     * L4 外围细丝：核心底边两侧各一条，3 段递减到 3.5% 透明度。
     * 它比拖尾长 15%、比拖尾细，作用是"光迹的尾巴还往前探"，不参与主体。
     */
    static const lv_opa_t FIL_OPA[3] = { 26, 17, 9 };
    for (int sd2 = -1; sd2 <= 1; sd2 += 2) {
        const float bx = xb + (float)sd2 * fnx * fil_off - (float)ox;
        const float by = yb + (float)sd2 * fny * fil_off - (float)oy;
        for (int i = 0; i < 3; i++) {
            const float t0 = (float)i / 3.0f;
            const float t1 = (float)(i + 1) / 3.0f;
            seg(&l, bx + tx * fil_len * t0, by + ty * fil_len * t0,
                bx + tx * fil_len * t1, by + ty * fil_len * t1, COL_FIL, 1, FIL_OPA[i]);
        }
    }

    /*
     * L5 主方向性拖影：从核心底边往观察者方向铺，宽度和亮度一起衰减。
     *
     * 段数按长度取（每段约 3px）：固定 6 段时，近端 30px 的拖尾会出现 5px 一级
     * 的台阶，远端 3px 的拖尾又被 6 段反复叠成硬边。亮度 60%→5.5% 走 f^1.2
     * —— 比 f^1.5 掉得慢，中段还留得住 30%，不然贴在纯黑上只剩"标线下面一层灰"。
     */
    const float ex = lx[1] - lx[0];
    const float ey = ly[1] - ly[0];
    const float mx = (lx[2] + lx[3]) * 0.5f;        /* 底边（近端）中点 */
    const float my = (ly[2] + ly[3]) * 0.5f;

    int tn = (int)(tail * (1.0f / 3.0f) + 0.5f);
    if (tn < 3) {
        tn = 3;
    } else if (tn > 16) {
        tn = 16;
    }
    for (int i = 0; i < tn; i++) {
        const float t0 = (float)i / (float)tn;
        const float t1 = (float)(i + 1) / (float)tn;
        const float s0 = 1.0f - 0.55f * t0;      /* 末端收到 45% 宽 */
        const float s1 = 1.0f - 0.55f * t1;
        const float d0 = tail * t0;
        const float d1 = tail * t1;

        float qx[4];
        float qy[4];
        qx[0] = mx + tx * d0 - ex * 0.5f * s0;
        qy[0] = my + ty * d0 - ey * 0.5f * s0;
        qx[1] = mx + tx * d0 + ex * 0.5f * s0;
        qy[1] = my + ty * d0 + ey * 0.5f * s0;
        qx[2] = mx + tx * d1 + ex * 0.5f * s1;
        qy[2] = my + ty * d1 + ey * 0.5f * s1;
        qx[3] = mx + tx * d1 - ex * 0.5f * s1;
        qy[3] = my + ty * d1 - ey * 0.5f * s1;

        const float f = 1.0f - t1;
        quad(&l, qx, qy, COL_TRAIL, (lv_opa_t)(14.0f + 140.0f * powf(f, 1.2f)));
    }
    quad(&l, lx, ly, COL_WHITE, LV_OPA_COVER);

    lv_canvas_finish_layer(c, &l);

    /* L6 局部光晕：只加在核心四边形外侧那一圈，半径随尺寸走 */
    dash_bloom((uint8_t *)buf, w, h, w * 4, lx, ly, hw * 0.50f + 0.7f, 0.28f);

    s->canvas = c;
    s->w = w;
    s->h = h;
    /* 锚点 = 近端（底边）中点：运行期把它对准当前近端的投影位置 */
    s->ax = (int32_t)(CX + (float)sd * road_off(u1) + 0.5f) - ox;
    s->ay = (int32_t)(road_y(u1) + 0.5f) - oy;
    /*
     * 分界行取"底边再往下让出光晕半径"：光晕是围着核心的一圈柔光，匀速时
     * 拖尾整段会被透明掉，分界若压在底边上，核心下沿那半圈光晕也会一起消失，
     * 核心看起来就是"上边有光、下边生硬"。
     */
    s->y_core = (int32_t)(yb + hw * 0.50f + 1.2f - (float)oy + 0.5f);
    return true;
}

/*
 * 光带精灵按"实际贴图位置 hx"重烤。
 *
 * 关键点：径向淡出必须按**屏幕**坐标算。早先把它按"直行位置"烘进图里，精灵整体
 * 平移时淡出圈跟着一起走 —— 转弯时光带的两端就跑到盘心外侧去了，屏幕上看到的就是
 * "两侧尖角扎进刻度盘"。现在每次烘焙都传入这一帧的贴图中心 hx，淡出圈恒定钉在盘心，
 * 于是不管转多少，光带最远只到 r≈194（刻度内圈），永远不会爬到刻度/外环上。
 *
 * 每次贴图中心挪动 4px 以上就整条重烤一次（约 1.5ms，横向 taper 已预计算、
 * 且不再 memset 整张图），一次完整打舵约 85 次，摊在整段转向里约 2% CPU。
 *
 * 曾经试过"只补烤淡出带那几十列"（因为淡出只依赖屏幕横向距离），但形状本身是
 * 跟着精灵平移的：不重烤的中间列会留着上一次位置的旧 alpha，转弯回正后光带
 * 就变成断断续续的残光，且再也不会恢复。所以这里必须整条重烤。
 */
static void glow_raster(int32_t hx)
{
    if (s_glow == NULL) {
        return;
    }
    const lv_image_dsc_t *img = lv_canvas_get_image(s_glow);
    const int32_t stride = (int32_t)img->header.stride;

    s_glow_ox = hx - s_glow_w / 2;      /* glow_field 里算径向淡出用的屏幕原点 */
    s_glow_hx = hx;
    /* 不用 memset：glow_field 会把每一列的 alpha 都写一遍（透明处写 0） */
    glow_field((uint8_t *)img->data, stride, s_glow_w, s_glow_h);
}

/* 地平线光带精灵（运行期只有这一份，跟着消失点走，形状固定） */
static bool prerender_glow(void)
{
    const int32_t w = GLOW_W_MAX;
    const int32_t h = GLOW_H;
    const int32_t ox = (int32_t)CX - w / 2;
    const int32_t oy = (int32_t)HORIZON_VIS_Y - h / 2;   /* 画出来的地平线，不是投影原点 */

    s_glow = lv_canvas_create(lv_screen_active());
    lv_obj_add_flag(s_glow, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_pos(s_glow, 0, 0);
    lv_obj_set_size(s_glow, w, h);

    void *buf = heap_caps_malloc((size_t)w * (size_t)h * 4u, MALLOC_CAP_SPIRAM);
    if (buf == NULL) {
        lv_obj_delete(s_glow);
        s_glow = NULL;
        return false;
    }
    memset(buf, 0, (size_t)w * (size_t)h * 4u);
    lv_canvas_set_buffer(s_glow, buf, w, h, LV_COLOR_FORMAT_ARGB8888);

    s_glow_ox = ox;
    s_glow_oy = oy;
    s_glow_h = h;
    s_glow_w = w;
    s_glow_hx = -100000;           /* 让第一帧无条件烤一次 */
    glow_tapers();                 /* 横向/纵向形状与位置无关，只算这一次 */
    return true;
}

/*
 * 车道标线外侧的放射细线：同一条透视式子 x = cx(u) ± f·off(u)，
 * 所以它天然和车道虚线共用同一个消失点、同一份弯 —— 转弯时不用另算方向。
 *
 * 为什么烘焙而不是每帧画线：LVGL 每次 lv_draw_line 都有自己的任务派发和掩码开销
 * （整帧只有 3 个 disc 就占了 0.9ms），8×2 根线逐帧画会吃掉好几毫秒。烘成一张
 * ARGB 图，运行期只是一次贴图；而且混合器对 a==0 的像素直接 continue，这张图
 * 99% 是透明的，一次贴图的实际代价跟它画了多少像素成正比，不跟包围盒成正比。
 */
static void hair_raster(void)
{
    if (s_hair == NULL) {
        return;
    }
    const lv_image_dsc_t *img = lv_canvas_get_image(s_hair);
    const int32_t stride = (int32_t)img->header.stride;
    uint8_t *buf = (uint8_t *)img->data;
    memset(buf, 0, (size_t)stride * (size_t)HAIR_H);

    /*
     * 每侧两根，两根之间的夹角要和"内根 vs 车道线"那个夹角相仿（等角扇）：
     *   车道线 34.3°、内根 f=1.60 -> 47.5°（差 13.2°），外根 f=2.55 -> 60.1°（差 12.6°）。
     * 角度是按 atan(f·0.683) 算的 —— 屏幕上 x 对 y 的斜率就是 f·(HB-OFF0)/202。
     * 代价是越靠外的越早被圆盘切掉：内根到 y≈279、外根到 y≈219 就出圈，
     * 这是几何决定的，不是画短了。
     */
    static const float f[HAIR_N] = {1.60f, 2.55f};
    static const float op[HAIR_N] = {0.235f, 0.180f};
    const float kr = 1.0f / (HAIR_R_OUT * HAIR_R_OUT - HAIR_R_IN * HAIR_R_IN);
    const float r2_out = HAIR_R_OUT * HAIR_R_OUT;

    for (int32_t y = 0; y < HAIR_H; y++) {
        const float ys = (float)(y + s_hair_oy) + 0.5f;
        const float dyc = ys - CY;
        const float ysq = dyc * dyc;

        /* 消失点附近淡入：细线是从那一团红光里"长"出来的，不是从一条横线开始。
         * 起点跟着"画出来的地平线"走：投影原点还在 134，但 134~162 已经是天空，
         * 细线要是从 134 长出来就会浮在地平线上方。 */
        float kin = (ys - HORIZON_VIS_Y) * (1.0f / 34.0f);
        if (kin <= 0.0f) {
            continue;
        }
        if (kin > 1.0f) {
            kin = 1.0f;
        }

        const float q = (ys - HORIZON_Y) / (ROAD_BOT - HORIZON_Y);
        const float u = powf(q, 0.45454545f);      /* 1/2.2，与 road_y 互逆 */
        const float off = road_off(u);
        const float cxs = road_cx(u);
        uint8_t *o = buf + (size_t)y * stride;

        for (int i = 0; i < HAIR_N; i++) {
            for (int sd = -1; sd <= 1; sd += 2) {
                const float xf = cxs + (float)sd * f[i] * off;
                const float xd = xf - CX;
                float rf = (r2_out - (ysq + xd * xd)) * kr;
                if (rf <= 0.0f) {
                    continue;
                }
                if (rf > 1.0f) {
                    rf = 1.0f;
                }
                const float a = op[i] * kin * rf;
                if (a < 0.004f) {
                    continue;
                }

                /* 逐行采样 + 横向覆盖率：两根像素做出抗锯齿 */
                const int32_t xi = (int32_t)xf;
                const float fr = xf - (float)xi;
                const int32_t x0 = xi - s_hair_ox;
                for (int k = 0; k < 2; k++) {
                    const int32_t xo = x0 + k;
                    if (xo < 0 || xo >= HAIR_W) {
                        continue;
                    }
                    const uint8_t aa = (uint8_t)(a * (k == 0 ? (1.0f - fr) : fr) * 255.0f + 0.5f);
                    if (aa > o[xo]) {
                        o[xo] = aa;               /* 同色叠加取较亮的一根 */
                    }
                }
            }
        }
    }
}

static bool prerender_hair(void)
{
    const int32_t w = HAIR_W;
    const int32_t h = HAIR_H;
    const int32_t ox = (int32_t)CX - HAIR_HALF_W;

    s_hair = lv_canvas_create(lv_screen_active());
    lv_obj_add_flag(s_hair, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_pos(s_hair, 0, 0);
    lv_obj_set_size(s_hair, w, h);

    /*
     * A8（只有 alpha，颜色由 recolor 给）而不是 ARGB8888：LVGL 对 A8 源图有一条
     * "直接把这张表当 mask 用"的快速路径（lv_draw_sw_img.c），每像素只读 1 字节；
     * ARGB8888 要读 4 字节，实测同样这张图每帧多花 3ms 以上，fps 从 28 掉到 22。
     */
    void *buf = heap_caps_malloc((size_t)w * (size_t)h, MALLOC_CAP_SPIRAM);
    if (buf == NULL) {
        lv_obj_delete(s_hair);
        s_hair = NULL;
        return false;
    }
    memset(buf, 0, (size_t)w * (size_t)h);
    lv_canvas_set_buffer(s_hair, buf, w, h, LV_COLOR_FORMAT_A8);

    s_hair_ox = ox;
    s_hair_oy = HAIR_Y0;
    s_hair_c = 1e9f;               /* 让第一帧无条件烤一次 */
    return true;
}

/*
 * ACCEL / BRAKE 指示灯精灵：把一行字按 (ang, r, tilt) 排成一张只包住自己的小图。
 * 字体只有常规体，没有 bold 字重，所以"加粗"用同一行字按 4 个亚像素偏移叠画实现
 * （0.7px 的偏移足以把笔画撑粗约 1px，且只是在初始化时多跑 4 遍）。
 *
 * 格式是 A8 而不是 ARGB8888：这张小图在每帧必刷的仪表带里（灯位 y≈389），
 * 省不掉，只能让它便宜。A8 源图走 LVGL 的 mask 快速路径（每像素读 1 字节），
 * 颜色由 draw 时的 recolor 给；暗态亮度直接烘进 alpha（opa=0.30），不用两个 dsc。
 */
static bool prerender_lbl(lbl_spr_t *s, const char *txt, float ang, float tilt,
                          uint32_t rgb, float opa)
{
    int32_t tw = 0;
    int32_t th = 0;
    const lv_image_dsc_t *img = text_bitmap(txt, &lv_font_montserrat_14, rgb, &tw, &th);
    if (img == NULL) {
        return false;
    }
    const uint8_t *src = (const uint8_t *)img->data;

    const float hw = (float)tw * 0.5f;
    const float hh = (float)th * 0.5f;
    const float aa = ang * 0.01745329f;
    const float xc = CX + cosf(aa) * LABEL_R;
    const float yc = CY + sinf(aa) * LABEL_R;
    const float rad = sqrtf(hw * hw + hh * hh) + 3.0f;

    const int32_t ox = (int32_t)floorf(xc - rad);
    const int32_t oy = (int32_t)floorf(yc - rad);
    const int32_t w = (int32_t)ceilf(xc + rad) - ox + 1;
    const int32_t h = (int32_t)ceilf(yc + rad) - oy + 1;
    if (w < 4 || h < 4 || w > 200 || h > 200) {
        return false;
    }

    lv_obj_t *c = lv_canvas_create(lv_screen_active());
    lv_obj_add_flag(c, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_pos(c, 0, 0);
    lv_obj_set_size(c, w, h);

    void *buf = heap_caps_malloc((size_t)w * (size_t)h, MALLOC_CAP_SPIRAM);
    if (buf == NULL) {
        lv_obj_delete(c);
        return false;
    }
    memset(buf, 0, (size_t)w * (size_t)h);
    lv_canvas_set_buffer(c, buf, w, h, LV_COLOR_FORMAT_A8);

    raster_t g;
    g.buf = (uint8_t *)buf;
    g.w = w;
    g.h = h;
    g.stride = w;
    g.argb = false;
    g.a8 = true;

    static const float bo[4][2] = {{0.0f, 0.0f}, {0.7f, 0.0f}, {0.0f, 0.7f}, {0.7f, 0.7f}};
    for (int k = 0; k < 4; k++) {
        stamp_img(&g, src, tw, th, ang, LABEL_R, tilt, rgb, opa,
                  (float)ox + bo[k][0], (float)oy + bo[k][1]);
    }

    s->canvas = c;
    s->w = w;
    s->h = h;
    s->ox = ox;
    s->oy = oy;
    return true;
}

static bool assets_build(void)
{
    /* 尺寸档：屏上长度按 1.13 等比，最高一档 1.8×1.13^30 ≈ 68px */
    float len = DASH_LEN0;
    for (int k = 0; k < DASH_SPR_N; k++) {
        s_len[k] = len;
        len *= DASH_LEN_R;
    }

    /* 静态层：466x466 RGB565，PSRAM */
    s_static = lv_canvas_create(lv_screen_active());
    lv_obj_add_flag(s_static, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_pos(s_static, 0, 0);
    lv_obj_set_size(s_static, SCREEN, SCREEN);

    void *buf = heap_caps_malloc((size_t)SCREEN * SCREEN * 2u, MALLOC_CAP_SPIRAM);
    if (buf == NULL) {
        return false;
    }
    lv_canvas_set_buffer(s_static, buf, SCREEN, SCREEN, LV_COLOR_FORMAT_RGB565);
    lv_canvas_fill_bg(s_static, lv_color_hex(COL_BG), LV_OPA_COVER);

    const lv_image_dsc_t *simg = lv_canvas_get_image(s_static);
    raster_t g = {
        .buf = (uint8_t *)simg->data, .w = SCREEN, .h = SCREEN,
        .stride = (int32_t)simg->header.stride, .argb = false
    };

    /*
     * 地平线不进静态层了：它的宽度和位置都要随转向变（收窄 + 跟着消失点走），
     * 所以整条都在运行期画，静态层只留刻度盘、外环和内圈文字。
     */
    {
        lv_layer_t l;
        lv_canvas_init_layer(s_static, &l);
        prerender_dial(&g, &l);
        lv_canvas_finish_layer(s_static, &l);
    }

    for (int k = 0; k < DASH_SPR_N; k++) {
        for (int sd = 0; sd < 2; sd++) {
            if (!prerender_dash(&s_spr[k][sd], k, sd ? 1 : -1)) {
                return false;
            }
        }
    }

    for (int i = 0; i < 6; i++) {
        if (!prerender_seg(&s_seg[i], i)) {
            return false;
        }
    }

    for (int i = 0; i < TICK_N; i++) {
        if (!prerender_tick_spr(&s_tspr[i], i)) {
            return false;
        }
    }
    tick_map_build();
    tick_boxes_build();

    if (!prerender_glow()) {
        return false;
    }

    if (!prerender_hair()) {
        return false;
    }

    /* 两个指示灯 × 亮/暗：ACCEL 在右（60°），BRAKE 在左（120°），字随弧切线倾斜 */
    for (int i = 0; i < 2; i++) {
        const char *txt = (i == 0) ? "ACCEL" : "BRAKE";
        const float ang = (i == 0) ? 60.0f : 120.0f;
        const float tilt = (i == 0) ? -30.0f : 30.0f;
        if (!prerender_lbl(&s_lbl[i][0], txt, ang, tilt, COL_AMBER, 0.30f)) {
            return false;
        }
        if (!prerender_lbl(&s_lbl[i][1], txt, ang, tilt, COL_AMBER, 1.0f)) {
            return false;
        }
    }
    return true;
}

/* -------------------------------------------------------------------------- */
/*  每帧绘制                                                                    */
/* -------------------------------------------------------------------------- */

static void blit_static(lv_layer_t *layer)
{
    lv_draw_image_dsc_t d;
    lv_draw_image_dsc_init(&d);
    d.src = lv_canvas_get_image(s_static);
    d.opa = LV_OPA_COVER;
    lv_area_t a;
    a.x1 = 0;
    a.y1 = 0;
    a.x2 = SCREEN - 1;
    a.y2 = SCREEN - 1;
    lv_draw_image(layer, &d, &a);
}

/*
 * 虚线变换：LVGL 的 lv_draw_image 变换路径每条要 malloc 一块临时缓冲再整块重采样，
 * 实测 0.44 ms/条（16 条 = 7 ms），完全不可用。这里自己反向映射到常驻暂存图，
 * 再当普通贴图画出去；同一帧里（会分多个脏区重画）用 key 缓存，同一组参数只算一次。
 *
 * 加速拖影也走这条路径：反向映射时把"拖尾那一段的纵向采样步长"乘以 1/trail_s，
 * 输出就沿着标线自己的长轴被压缩或拉长 —— 贴图次数不变、不新增 draw call，每像素
 * 只多一次比较。分段点是核心底边（y_core）：核心那一段永远 1:1 采样不动，只有它
 * 下方的拖尾跟着加速度变长 —— 设计稿要的是"白色主体锐利、光迹延伸"，整块一起拉
 * 会把标线本身越拉越长，加速时反而看不出"核心"。
 */
#define ROT_MAX      24
#define ROT_AREA_MAX (200 * 260)   /* 单张暂存图上限（px），防异常值吃光 PSRAM */

typedef struct {
    uint8_t *buf;
    lv_image_dsc_t dsc;
    uint32_t cap;                  /* 已分配字节数：按实际包围盒增大，不再固定 64×64 */
} rotspr_t;

static rotspr_t s_rot[ROT_MAX];
static int32_t s_rot_key[ROT_MAX];
static int s_rot_n = 0;

static void rot_reset(void)
{
    s_rot_n = 0;
}

/*
 * 绕精灵锚点旋转 (rot: 0.1°)、再把"核心以下那一段"按 trail_s 压缩/拉长，贴到 (ax_s, ay_s)。
 * trail_s = 输出长度 / 烘焙长度（1.0 = 原样，0.03 ≈ 收成一条线）；gate 是拖尾行的 alpha
 * 缩放（0..256，匀速时给 0 就等于不画）。返回 false 表示这次不做变换。
 */
static bool blit_dash_rot(lv_layer_t *layer, const dash_spr_t *s,
                          int32_t ax_s, int32_t ay_s, int32_t rot, lv_opa_t opa,
                          float trail_s, int32_t gate)
{
    const lv_image_dsc_t *img = lv_canvas_get_image(s->canvas);
    const int32_t sw = (int32_t)img->header.w;
    const int32_t sh = (int32_t)img->header.h;
    const int32_t stride = (int32_t)img->header.stride;
    const uint8_t *src = (const uint8_t *)img->data;

    const float th = (float)rot * 0.0017453293f;
    const float ct = cosf(th);
    const float st = sinf(th);
    /* 下限兜底：只要 >0 就不会把整块翻过来（匀速时给的是 0.03，不是 0） */
    const float S = trail_s > 0.02f ? trail_s : 0.02f;
    const float inv = 1.0f / S;

    /*
     * 分段拉伸：以核心底边 vp 为不动点，只有它下方（拖尾，朝观察者这一侧）被拉开：
     *     b <= vp（核心）    -> b
     *     b >  vp（拖尾）    -> (b - vp)·S + vp
     * 所以核心在屏幕上纹丝不动、边缘保持 1:1 采样不抖，光迹朝屏幕下方延伸。
     */
    const float vp = (float)(s->y_core - s->ay);
    const float ytop = -(float)s->ay;
    const float ybot = (float)(sh - s->ay);
    const float ytop_s = ytop;
    const float ybot_s = (ybot - vp) * S + vp;

    /* 锚点为原点，四角（按拉伸后的纵向范围）旋转后的外接框 */
    float minx = 1e9f;
    float maxx = -1e9f;
    float miny = 1e9f;
    float maxy = -1e9f;
    for (int k = 0; k < 4; k++) {
        const float ux = (float)((k & 1) ? (sw - s->ax) : -s->ax);
        const float vy = (k & 2) ? ybot_s : ytop_s;
        const float rx = ux * ct - vy * st;
        const float ry = ux * st + vy * ct;
        minx = LV_MIN(minx, rx);
        maxx = LV_MAX(maxx, rx);
        miny = LV_MIN(miny, ry);
        maxy = LV_MAX(maxy, ry);
    }

    const int32_t u0 = (int32_t)floorf(minx);
    const int32_t v0 = (int32_t)floorf(miny);
    const int32_t w = (int32_t)ceilf(maxx) + 1 - u0;
    const int32_t h = (int32_t)ceilf(maxy) + 1 - v0;
    if (w < 1 || h < 1 || (int64_t)w * (int64_t)h > ROT_AREA_MAX) {
        return false;               /* 异常尺寸，交回原样贴图 */
    }

    /*
     * 缓存 key：精灵(6bit) + 角度(11bit) + 拖尾比例(9bit，0..256)。
     * 角度要 +1024 再掩码：rot 是 -850..850，直接 &1023 会让 +174 和 -850 撞在一起。
     * 拖尾比例不能用 1/128 的"拉伸档"——匀速时 S≈0.03，旧写法全被夹到 -64，
     * 于是所有"几乎没有拖尾"的块会共用同一张暂存图（几何是按第一个算的）。
     */
    const int32_t sq = (int32_t)(S * 256.0f + 0.5f);
    const int32_t key = ((int32_t)(s - &s_spr[0][0]) << 20) |
                        (((rot + 1024) & 2047) << 9) | (sq & 511);

    int slot = -1;
    for (int i = 0; i < s_rot_n; i++) {
        if (s_rot_key[i] == key) {
            slot = i;
            break;
        }
    }

    if (slot < 0) {
        if (s_rot_n >= ROT_MAX) {
            return false;
        }
        slot = s_rot_n++;
        s_rot_key[slot] = key;

        rotspr_t *r = &s_rot[slot];
        const uint32_t need = (uint32_t)((size_t)w * (size_t)h * 4u);
        if (r->buf == NULL || r->cap < need) {
            if (r->buf != NULL) {
                heap_caps_free(r->buf);
            }
            r->buf = heap_caps_malloc(need, MALLOC_CAP_SPIRAM);
            r->cap = r->buf != NULL ? need : 0;
            if (r->buf == NULL) {
                return false;
            }
            memset(&r->dsc, 0, sizeof(r->dsc));
            r->dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
            r->dsc.header.cf = LV_COLOR_FORMAT_ARGB8888;
            r->dsc.data = r->buf;
        }
        r->dsc.header.w = (uint32_t)w;
        r->dsc.header.h = (uint32_t)h;
        r->dsc.header.stride = (uint32_t)(w * 4);
        r->dsc.data_size = need;
        memset(r->buf, 0, need);

        /*
         * 反变换用 16.16 定点逐像素累加。纵向步长在核心区是 st、拖尾区是 st/S，
         * 所以一行里可能跨过分界列：跨过时把源坐标对齐到 vp（消除累积误差）
         * 再换步长。每像素只多一次比较。
         */
        const int32_t ct_f = (int32_t)(ct * 65536.0f);
        const int32_t st_core_f = (int32_t)(st * 65536.0f);
        const int32_t st_trail_f = (int32_t)(st * inv * 65536.0f);
        const int32_t vp_f = s->y_core << 16;
        const int32_t ax_f = s->ax << 16;
        const int32_t ay_f = s->ay << 16;

        for (int32_t j = 0; j < h; j++) {
            const float vy = (float)(v0 + j) + 0.5f;
            const float ux0 = (float)u0 + 0.5f;
            const float b0 = -ux0 * st + vy * ct;       /* 未拉伸的局部纵坐标 */
            const bool core = (b0 <= vp);
            const float bs = core ? b0 : (b0 - vp) * inv + vp;
            int32_t su = (int32_t)((ux0 * ct + vy * st) * 65536.0f) + ax_f;
            int32_t sv = (int32_t)(bs * 65536.0f) + ay_f;

            int32_t ic = w;                             /* 本行核心/拖尾分界列 */
            if ((b0 > vp && st > 0.0f) || (b0 < vp && st < 0.0f)) {
                const float tt = (b0 - vp) / st;
                ic = (int32_t)ceilf(tt);
                if (ic < 0) {
                    ic = 0;
                } else if (ic > w) {
                    ic = w;
                }
            }
            int32_t step = core ? st_core_f : st_trail_f;
            uint8_t *o = r->buf + (size_t)j * (size_t)w * 4u;

            for (int32_t i = 0; i < w; i++, su += ct_f, o += 4) {
                if (i == ic) {
                    sv = vp_f;
                    step = core ? st_trail_f : st_core_f;
                }
                const int32_t ix = su >> 16;
                const int32_t iy = sv >> 16;
                sv -= step;                 /* 步长每行可能换一次，不能写在 for 头里 */
                if (ix < 0 || iy < 0 || ix >= sw || iy >= sh) {
                    continue;
                }
                const uint8_t *p = src + (size_t)iy * (size_t)stride + (size_t)ix * 4u;
                if (p[3] == 0) {
                    continue;
                }
                o[0] = p[0];
                o[1] = p[1];
                o[2] = p[2];
                /* 拖尾行按 gate 缩放 alpha：匀速时 gate=0，这几行等于不存在 */
                const int32_t al = (iy >= s->y_core) ? (((int32_t)p[3] * gate) >> 8) : (int32_t)p[3];
                o[3] = (uint8_t)(al > 255 ? 255 : al);
            }
        }
    }

    lv_draw_image_dsc_t d;
    lv_draw_image_dsc_init(&d);
    d.src = &s_rot[slot].dsc;
    d.opa = opa;

    lv_area_t a;
    a.x1 = ax_s + u0;
    a.y1 = ay_s + v0;
    a.x2 = a.x1 + w - 1;
    a.y2 = a.y1 + h - 1;
    if (a.y2 > (int32_t)ROAD_DRAW_BOT) {
        a.y2 = (int32_t)ROAD_DRAW_BOT;      /* 可见下沿：路面不碰刻度盘 */
    }
    lv_draw_image(layer, &d, &a);
    return true;
}

static void blit_dash(lv_layer_t *layer, const dash_spr_t *s, float cx, float cy,
                      int32_t rot, lv_opa_t opa, float trail_s, int32_t gate)
{
    const int32_t ax_s = (int32_t)snapf(cx);
    const int32_t ay_s = (int32_t)snapf(cy);

    /*
     * 只要拖尾不是"原样"就得重采样：匀速时它被压成一条线（gate=0，等于不画），
     * 加速中段被压到某个比例；只有满加速 + 直行才走原样贴图（整块贴最便宜）。
     * 转角大到远端明显挪位时同样要转：锚点在近端，最远的像素离锚点 h 而不是 h/2。
     */
    bool need = (trail_s < 0.995f);
    if (!need && rot != 0) {
        const float err = (float)s->h * fabsf(sinf((float)rot * 0.00174533f));
        need = (err >= 1.0f);
    }
    if (need && blit_dash_rot(layer, s, ax_s, ay_s, rot, opa, trail_s, gate)) {
        return;
    }

    lv_draw_image_dsc_t d;
    lv_draw_image_dsc_init(&d);
    d.src = lv_canvas_get_image(s->canvas);
    d.opa = opa;
    lv_area_t a;
    a.x1 = ax_s - s->ax;                    /* 锚点对准路面投影像素 */
    a.y1 = ay_s - s->ay;
    a.x2 = a.x1 + s->w - 1;
    a.y2 = a.y1 + s->h - 1;
    if (a.y2 > (int32_t)ROAD_DRAW_BOT) {
        a.y2 = (int32_t)ROAD_DRAW_BOT;      /* 可见下沿：路面不碰刻度盘 */
    }
    lv_draw_image(layer, &d, &a);
}

static void draw_horizon_dyn(lv_layer_t *layer)
{
    if (s_glow == NULL) {
        return;
    }

    /*
     * 文档 09：中央红色高光跟着道路的消失点走（Hx = cx + f·b）。
     *
     * 但要注意：Hx 是"无限远"的极限位移，而光斑是画在 HORIZON_VIS_Y 这一行上的
     * 亮斑，这一行比投影原点低 28px。z = K/28 ≈ 7.8 处路面中心线只走到
     * 1 - (LB/z)(1-e^-z/LB) ≈ 64% 的 HX_MAX，所以按满位移放，光斑会比道路
     * 中心线偏外 1/3（满舵 ≈ 60px）—— 转向时看上去"道路没对准亮点"。
     * 取路面中心线在 HORIZON_VIS_Y 这一行的 x，光斑就永远落在道路中心线的
     * 延长线上，转弯时跟着一起走。
     *
     * 横向半长固定，超出的部分由"钉死在盘心的径向淡出"收掉 —— 所以光带整体平移
     * 也不会顶到刻度盘上。整条内容随精灵平移，所以位置一变就整条重烤；
     * 4px 的量化步长是淡出圈的滞后量：尖端最多多探出去 4px，且那一段 alpha 已很低。
     */
    const float k = fabsf(s_ax);
    const int32_t hx = (int32_t)snapf(road_cx_y(HORIZON_VIS_Y));
    const int32_t dhx = hx - s_glow_hx;

    if (s_glow_hx < -9999 || dhx <= -4 || dhx >= 4) {
        glow_raster(hx);
    }

    lv_draw_image_dsc_t d;
    lv_draw_image_dsc_init(&d);
    d.src = lv_canvas_get_image(s_glow);
    d.opa = (lv_opa_t)(200.0f + 55.0f * (k > 1.0f ? 1.0f : k));

    lv_area_t a;
    a.x1 = hx - s_glow_w / 2;
    a.y1 = s_glow_oy;
    a.x2 = a.x1 + s_glow_w - 1;
    a.y2 = s_glow_oy + s_glow_h - 1;
    lv_draw_image(layer, &d, &a);
}

/*
 * 外侧放射细线：贴着固定包围盒贴一次图。
 * 内容只在"曲率变了 0.095"之后重烤（约 21 档），所以转向过程中绝大多数帧只是贴图；
 * 重烤代价 = 一次 250KB memset + 167 行 × 8 根线的逐行采样，远低于一帧预算。
 */
static void draw_hair_dyn(lv_layer_t *layer)
{
    if (s_hair == NULL) {
        return;
    }
    float c = s_curve;
    if (c < -1.0f) {
        c = -1.0f;
    } else if (c > 1.0f) {
        c = 1.0f;
    }
    if (fabsf(s_hair_c - c) > 0.095f) {
        s_hair_c = c;
        hair_raster();
    }

    lv_draw_image_dsc_t d;
    lv_draw_image_dsc_init(&d);
    d.src = lv_canvas_get_image(s_hair);
    d.opa = LV_OPA_COVER;
    d.recolor = lv_color_hex(COL_FIL);     /* A8 源图没有颜色，颜色只能从这里来 */

    lv_area_t a;
    a.x1 = s_hair_ox;
    a.y1 = s_hair_oy;
    a.x2 = a.x1 + HAIR_W - 1;
    a.y2 = a.y1 + HAIR_H - 1;
    lv_draw_image(layer, &d, &a);
}

static float road_y(float u)
{
    return HORIZON_Y + (ROAD_BOT - HORIZON_Y) * powf(u, 2.2f);
}

static float road_off(float u)
{
    /*
     * 必须与 road_y 同幂次，x = CX ± (OFF0 + k*(y - HORIZON_Y)) 才是直线。
     * 早先用 u^1.15，屏幕上是 x ∝ (y-150)^0.52 的曲线：中段向外鼓、靠近底部
     * 又急速内收，屏上看着就是"两边虚线向内弯"。
     *
     * OFF0 是地平线处的半宽：设计稿里路面在 y=150 处仍有宽度，两条车道线
     * 是在屏幕上方（y≈130，画外）才交汇的。取 0 就是纯透视、远端收成一点；
     * 取 14 与设计稿一致。改了它，两条线依然是笔直的，只是消失点上移。
     */
    return ROAD_OFF0 + (ROAD_HALF_BOT - ROAD_OFF0) * powf(u, 2.2f);
}

/*
 * 道路中心线（设计文档 8.2）：Xc(z) = b[z - Lb(1 - e^(-z/Lb))]，
 * 对 z 的斜率 q(z) = b(1 - e^(-z/Lb))，z→∞ 时趋于常数 —— 所以远端是"固定角度
 * 斜出去"，不会像纯二次曲线那样把消失点推到屏外。
 *
 * 投影到屏幕（y = HORIZON_Y + K/z，K = ROAD_BOT - HORIZON_Y）后，
 * 中心线相对 CX 的偏移就是 (f·b)·[1 - (Lb/z)(1 - e^(-z/Lb))]，
 * 其中 f·b 正是设计文档 09 里的理论消失点位移 Hx - cx。这里用 HX_MAX·s_curve 表示。
 */
static float road_cx(float u)
{
    const float z = 1.0f / powf(u, 2.2f);          /* 深度参数：u=1 -> z=1 */
    const float e = expf(-z / ROAD_LB);
    return CX + s_curve * HX_MAX * (1.0f - (ROAD_LB / z) * (1.0f - e));
}

/*
 * 上面两个函数需要 u，但运行期是从 z 直接得到 y 的，再由 y 反解 u^2.2 = (y-150)/202：
 * 半宽是 y 的线性函数，中心线只差一个 z = 202/(y-150) 和一次 expf。
 * 这样每帧画标线不用再调一次 powf（单条 6 次 × 7 条，省下几十微秒）。
 */
static float road_off_y(float y)
{
    return ROAD_OFF0 + (ROAD_HALF_BOT - ROAD_OFF0) *
           ((y - HORIZON_Y) / (ROAD_BOT - HORIZON_Y));
}

static float road_cx_y(float y)
{
    const float z = (ROAD_BOT - HORIZON_Y) / (y - HORIZON_Y);
    const float e = expf(-z / ROAD_LB);
    return CX + s_curve * HX_MAX * (1.0f - (ROAD_LB / z) * (1.0f - e));
}

/* 车道虚线：按世界深度 z 铺开（真透视），每段一次贴图（拖尾已烘在精灵里） */
static void draw_road(lv_layer_t *layer)
{    const float K = ROAD_BOT - HORIZON_Y;
    const float L = s_duty * DASH_P_Z;      /* 当前标线的世界长度：加速拉长、刹车压短 */

    /*
     * 拖影长度由"明显加速"驱动，不是常驻的：
     *   s_blur ≤ TRAIL_DEAD（约 0.175G 以内）→ 拖尾收成 0，屏幕上只剩干净的点线
     *   （视觉暂留里匀速本就没有拖影）；往上线性涨到满加速 → 拖尾铺满烘焙长度。
     * 实现上不另画一条：精灵里烘的是 0.55×段长的拖尾，这里只给两个量——
     *   trail_s = 输出长度 / 烘焙长度（0.03 就是收成一条线，配 gate=0 等于不画）
     *   gate    = 拖尾那几行 alpha 的缩放（0..256），避免压缩后露出一条亮边
     * 因为 bbox 是按 trail_s 算的，匀速时这块精灵的包围盒就只剩核心大小。
     */
    float tr = (s_blur - TRAIL_DEAD) * (1.0f / (1.0f - TRAIL_DEAD));
    if (tr < 0.0f) {
        tr = 0.0f;
    } else if (tr > 1.0f) {
        tr = 1.0f;
    }
    /* 前 30% 淡入，别让拖尾"啪"地跳出来 */
    float gf = tr * 3.5f;
    if (gf > 1.0f) {
        gf = 1.0f;
    }
    const int32_t gate = (int32_t)(gf * 256.0f);

    for (int i = 0; i < DASH_SLOTS; i++) {
        /* 近端深度：相位 0 时最近的一段正好落在 DASH_Z_LO（y≈312） */
        const float zn = DASH_Z_LO + DASH_P_Z * ((float)i - s_dash_ph);
        if (zn < 0.45f) {
            continue;                       /* 已经从观察者脚底下走过去了 */
        }
        const float zf = zn + L;
        const float yn = HORIZON_Y + K / zn;   /* 近端（屏幕下方） */
        const float yf = HORIZON_Y + K / zf;   /* 远端（屏幕上方） */
        if (yf >= ROAD_DRAW_BOT) {
            continue;                       /* 整段都在可见下沿之外 */
        }
        const float len = yn - yf;
        if (len < DASH_LEN_MIN) {
            continue;                       /* 远端碎成一簇，来不及看清 */
        }

        /* 对数域取最近档：档间尺寸差恒定，切换点落在两档中间 */
        int k = (int)(logf(len * (1.0f / DASH_LEN0)) / DASH_LEN_LN + 0.5f);
        if (k < 0) {
            k = 0;
        } else if (k > DASH_SPR_N - 1) {
            k = DASH_SPR_N - 1;
        }

        /*
         * 拖尾上限 = 半格间隙。间隙在 z 上是 P-L，落到屏上是"下面那一段的远端"
         * 减本段近端。加速时 L 变大、间隙收窄，拖尾必须跟着压，否则两条标线会连成一条。
         * 下面那一段已经贴到眼前（zg 很小）时没有可见间隙，按"不限"处理。
         */
        const float zg = zn - DASH_P_Z + L;
        const float gap = (zg > 0.45f) ? (HORIZON_Y + K / zg - yn) : (K * 0.5f);
        float btail = s_len[k] * DASH_TAIL_K;
        if (btail > TAIL_MAX_PX) {
            btail = TAIL_MAX_PX;
        }
        float tr_eff = tr;
        if (btail > 0.01f) {
            const float cap = (0.5f * gap) / btail;
            if (cap < tr_eff) {
                tr_eff = cap;
            }
        }
        if (tr_eff < 0.0f) {
            tr_eff = 0.0f;
        }

        const float cxn = road_cx_y(yn);
        const float cxf = road_cx_y(yf);
        const float hwn = road_off_y(yn);
        const float hwf = road_off_y(yf);

        const float dx = cxn - cxf;         /* 近端 - 远端：与旧版同向 */
        const float dhw = hwn - hwf;
        const float dy = len;

        const float trail_s = 0.03f + 0.97f * tr_eff;

        for (int sd = -1; sd <= 1; sd += 2) {
            /*
             * 精灵里那块标线是按"直路"画的：它自己的长轴已经带着透视 splay
             * （x 从 CX+sd·off(uf) 变到 CX+sd·off(un)）。所以这里不能直接套中心线的
             * 弯角，只能补"弯"比"直"多出来的那一段：
             *     rot = 该侧车道线切线角 - 该侧直路倾角
             *         = atan2(-(dx + sd·dhw), dy) - atan2(-(sd·dhw), dy)
             * s_curve→0 时 dx→0，rot 自动回到 0，不用另加门限。
             * 早先直接套中心线弯角等于把 splay 算了两遍：远端左右两侧分别多转
             * +30°/-27°，屏幕上就是标线横切过路面、完全不贴路径。
             */
            const float t_ang = atan2f(-(dx + (float)sd * dhw), dy);
            const float f_ang = atan2f(-((float)sd * dhw), dy);
            int32_t rot = (int32_t)((t_ang - f_ang) * 572.95780f);   /* 弧度 -> 0.1° */
            if (rot > 850) {
                rot = 850;
            } else if (rot < -850) {
                rot = -850;
            }

            const float px = cxn + (float)sd * hwn;   /* 近端（锚点） */
            const float py = yn;

            /*
             * 转弯幅度大时远端会顶到刻度盘：越靠近内圈越淡，过了 186 就不画，
             * 免得留一条生硬的截断。取**远端**判半径：近端已经压到可见下沿附近，
             * 用它的半径会把最下面那段无端调暗。
             */
            const float fx = cxf + (float)sd * hwf;
            const float rr = sqrtf((fx - CX) * (fx - CX) + (yf - CY) * (yf - CY));
            float a = (186.0f - rr) * (1.0f / 22.0f);
            if (a <= 0.0f) {
                continue;
            }
            if (a > 1.0f) {
                a = 1.0f;
            }

            blit_dash(layer, &s_spr[k][sd > 0 ? 1 : 0], px, py, rot,
                      (lv_opa_t)(a * 255.0f), trail_s, gate);
        }
    }
}

/* 外环：只贴"比基准更亮"的那几段遮罩，静态底已经烘在静态层里 */
static void draw_ring_dyn(lv_layer_t *layer)
{
    for (int i = 0; i < 6; i++) {
        if (s_seg_opa[i] <= SEG_BASE + 3) {
            continue;
        }
        const seg_spr_t *g = &s_seg[i];
        if (g->canvas == NULL) {
            continue;
        }

        lv_draw_image_dsc_t d;
        lv_draw_image_dsc_init(&d);
        d.src = lv_canvas_get_image(g->canvas);
        d.opa = (lv_opa_t)((int)s_seg_opa[i] - (int)SEG_BASE);

        lv_area_t a;
        a.x1 = g->ox;
        a.y1 = g->oy;
        a.x2 = g->ox + g->w - 1;
        a.y2 = g->oy + g->h - 1;
        lv_draw_image(layer, &d, &a);
    }
}

/* 点亮的刻度：每个方向按格数由中心向两侧铺，整格贴图 */
static void draw_ticks_dyn(lv_layer_t *layer)
{
    for (int d = 0; d < 4; d++) {
        const int n = s_tick_drawn[d];
        for (int j = 0; j < n; j++) {
            const tick_spr_t *t = &s_tspr[s_tick_ix[d][j]];

            lv_draw_image_dsc_t dd;
            lv_draw_image_dsc_init(&dd);
            dd.src = &t->dsc;
            dd.opa = LV_OPA_COVER;

            lv_area_t a;
            a.x1 = t->ox;
            a.y1 = t->oy;
            a.x2 = t->ox + (int32_t)t->dsc.header.w - 1;
            a.y2 = t->oy + (int32_t)t->dsc.header.h - 1;
            lv_draw_image(layer, &dd, &a);
        }
    }
}

/*
 * G 小球 = G-G 图上的那个点：加速度指向哪，球就偏到哪。
 * 必须和路面弯曲 s_curve、四方向刻度 s_dir 同一套符号（ay>0 = 向右加速），
 * 否则"转弯时路面往右掰、球却往左飘"，看着就像方向反了。
 */
static void draw_gauge_dyn(lv_layer_t *layer)
{
    const float rr = GAUGE_R - 16.0f;
    const float bx = snapf(CX + s_ay * rr);
    const float by = snapf(GAUGE_Y - s_ax * rr);
    disc(layer, bx, by, 9.0f, COL_RED, 90);
    disc(layer, bx, by, 5.0f, COL_RED, LV_OPA_COVER);
    /* 左上偏一点的白点当高光：小球从"红色圆点"变成有厚度的球 */
    disc(layer, bx - 1.4f, by - 1.6f, 1.9f, COL_WHITE, 210);
}

/*
 * ACCEL / BRAKE 指示灯：只贴当前状态的那两张（另一侧保持暗态）。
 * 灯位在 y≈389，正好落在每帧必刷的仪表带里 —— 这个相交判断实测省不下东西，
 * 留着只是防止以后把灯挪到带外时白贴（挪出去就该省掉两次 draw call 的固定开销）。
 */
static void draw_lbl_dyn(lv_layer_t *layer)
{
    for (int i = 0; i < 2; i++) {
        const lbl_spr_t *s = &s_lbl[i][s_lbl_on == i ? 1 : 0];
        if (s->canvas == NULL) {
            continue;
        }
        lv_area_t a;
        a.x1 = s->ox;
        a.y1 = s->oy;
        a.x2 = a.x1 + s->w - 1;
        a.y2 = a.y1 + s->h - 1;

        /* lv_refr_area() 在调本回调前把 layer->_clip_area 设成当前刷新区域 */
        const lv_area_t *c = &layer->_clip_area;
        if (a.x2 < c->x1 || a.x1 > c->x2 || a.y2 < c->y1 || a.y1 > c->y2) {
            continue;
        }

        lv_draw_image_dsc_t d;
        lv_draw_image_dsc_init(&d);
        d.src = lv_canvas_get_image(s->canvas);
        d.opa = LV_OPA_COVER;
        d.recolor = lv_color_hex(COL_AMBER);   /* A8 源图没有颜色 */
        lv_draw_image(layer, &d, &a);
    }
}

static void canvas_draw_cb(lv_event_t *e)
{
    const int64_t t0 = esp_timer_get_time();
    lv_layer_t *layer = lv_event_get_layer(e);

    /* horizon 一项 = 静态层整块 blit + 地平线动态增亮；road 只算外侧细线 + 虚线 */
    blit_static(layer);
    draw_horizon_dyn(layer);
    const int64_t t1 = esp_timer_get_time();
    draw_hair_dyn(layer);
    draw_road(layer);
    const int64_t t2 = esp_timer_get_time();
    draw_ring_dyn(layer);
    draw_ticks_dyn(layer);
    draw_lbl_dyn(layer);
    const int64_t t3 = esp_timer_get_time();
    draw_gauge_dyn(layer);
    const int64_t t4 = esp_timer_get_time();

    s_draw_us += (uint32_t)(t4 - t0);
    s_el_us[0] += (uint32_t)(t1 - t0);
    s_el_us[1] += (uint32_t)(t2 - t1);
    s_el_us[2] += (uint32_t)(t3 - t2);
    s_el_us[3] += (uint32_t)(t4 - t3);
}

/* -------------------------------------------------------------------------- */
/*  标脏                                                                        */
/* -------------------------------------------------------------------------- */

static void band_push(int32_t x1, int32_t y1, int32_t x2, int32_t y2)
{
    if (x1 < 0) {
        x1 = 0;
    }
    if (y1 < 0) {
        y1 = 0;
    }
    if (x2 > SCREEN - 1) {
        x2 = SCREEN - 1;
    }
    if (y2 > SCREEN - 1) {
        y2 = SCREEN - 1;
    }
    if (x2 < x1 || y2 < y1) {
        return;
    }

    /*
     * 横向必须"起点偶数 + 宽度偶数"，否则一行像素不是 4 字节整数倍，
     * 面板每行会错开 1 px —— 画面就变成 45° 斜拉（实测：x1=83、宽 301 时必现）。
     * 466 本身是偶数，所以整页宽天然满足；定宽窗口一定要对齐。
     */
    x1 &= ~1;
    x2 |= 1;
    if (x2 > SCREEN - 1) {
        x2 = SCREEN - 1;
    }

    /*
     * 纵向必须落在 BAND_Y_GRID 网格上。LVGL 是"从脏区 y1 起、每 max_row 行切一刀"
     * （lv_refr.c: refr_invalid_areas），max_row 就是 draw buffer 高度（UI_FLUSH_LINES）。
     * 脏区 y1 一变，所有窗口边界就整体平移 —— 比如 118..426 与并进刻度框后的
     * 20..426，边界从 118+48k 变成 20+48k，正好差 2 px。这块屏的局部窗口写入对
     * 起点敏感，于是每帧窗口一换位，屏上固定元素就上下抽 1~2 px。
     * 对齐到网格后每帧窗口边界恒定，合成哪几条带都不再影响落点。
     */
    y1 = (y1 / BAND_Y_GRID) * BAND_Y_GRID;
    y2 = ((y2 + BAND_Y_GRID) / BAND_Y_GRID) * BAND_Y_GRID - 1;
    if (y2 > SCREEN - 1) {
        y2 = SCREEN - 1;
    }

    if (s_band_n >= BAND_MAX) {
        return;
    }
    lv_area_t a;
    a.x1 = x1;
    a.y1 = y1;
    a.x2 = x2;
    a.y2 = y2;
    s_bands[s_band_n++] = a;
}

static void band_flush(void)
{
    bool merged = true;
    while (merged) {
        merged = false;
        for (int i = 0; i < s_band_n && !merged; i++) {
            for (int j = i + 1; j < s_band_n; j++) {
                if (s_bands[i].x1 <= s_bands[j].x2 + 1 && s_bands[j].x1 <= s_bands[i].x2 + 1 &&
                        s_bands[i].y1 <= s_bands[j].y2 + 1 && s_bands[j].y1 <= s_bands[i].y2 + 1) {
                    lv_area_t u;
                    u.x1 = LV_MIN(s_bands[i].x1, s_bands[j].x1);
                    u.y1 = LV_MIN(s_bands[i].y1, s_bands[j].y1);
                    u.x2 = LV_MAX(s_bands[i].x2, s_bands[j].x2);
                    u.y2 = LV_MAX(s_bands[i].y2, s_bands[j].y2);
                    s_bands[i] = u;
                    s_bands[j] = s_bands[s_band_n - 1];
                    s_band_n--;
                    merged = true;
                    break;
                }
            }
        }
    }

    for (int i = 0; i < s_band_n; i++) {
        lv_obj_invalidate_area(s_canvas, &s_bands[i]);
        s_bytes += (uint32_t)(s_bands[i].x2 - s_bands[i].x1 + 1) *
                   (uint32_t)(s_bands[i].y2 - s_bands[i].y1 + 1) * 2u;
        s_rects++;
    }
    s_band_n = 0;
}

static void label_set(lv_obj_t *label, const char *text, int32_t pad)
{
    lv_area_t before;
    lv_obj_get_coords(label, &before);
    band_push(0, before.y1 - pad, SCREEN - 1, before.y2 + pad);
    band_flush();
    lv_label_set_text(label, text);
}

static void invalidate_seg(int i)
{
    /*
     * 脏区必须盖住整段环（它是弧，纵向跨度可达 80px），不能只标中心点附近：
     * 早先按 y±46 标脏，弧两端永远刷新不到，高亮会"卡"在屏上。
     *
     * 横向一律整页宽：这块屏（CO5300 + QSPI + partial）对非整页宽的窗口写入
     * 不可靠 —— 元素会被写成半新半旧，看着就是"被扯动/位移 1~2 px"。
     * plane 那边踩过同一个坑（docs/zh/plane-game-design.md 6.2），结论一样。
     */
    const seg_spr_t *g = &s_seg[i];
    if (g->canvas == NULL) {
        return;
    }

    band_push(0, g->oy - 2, SCREEN - 1, g->oy + g->h + 1);
}

/*
 * 刻度点亮区：用该方向的"最外格"外接框一次性标脏（框是预渲染时算好的），
 * 格数变化时连旧格一起盖住，不必逐格算。同样只取纵向范围、横向整页宽。
 */
static void invalidate_tick(int d)
{
    const lv_area_t *b = &s_tick_box[d];
    if (b->x2 < b->x1 || b->y2 < b->y1) {
        return;
    }
    band_push(0, b->y1, SCREEN - 1, b->y2);
}

/* -------------------------------------------------------------------------- */
/*  对外接口                                                                    */
/* -------------------------------------------------------------------------- */

void dash_scene_init(lv_obj_t *parent)
{
    s_canvas = lv_obj_create(parent);
    lv_obj_set_size(s_canvas, SCREEN, SCREEN);
    lv_obj_set_pos(s_canvas, 0, 0);
    lv_obj_set_style_bg_opa(s_canvas, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_canvas, 0, 0);
    lv_obj_set_style_radius(s_canvas, 0, 0);
    lv_obj_set_style_pad_all(s_canvas, 0, 0);
    lv_obj_set_scrollable(s_canvas, false);
    lv_obj_set_clickable(s_canvas, false);
    lv_obj_add_event_cb(s_canvas, canvas_draw_cb, LV_EVENT_DRAW_MAIN, NULL);

    /*
     * 感知层状态字：摆在水平线上方的留白里（y 98..114）。
     * 12 点恢复成原始表盘 + 空缺，不再占用刻度和刻度环之间的空间。
     * 水平线光晕精灵占 y 118..182，这里留 4 px 净空；
     * 且只有文字变化时才重绘（不在 horizon 的逐帧 dirty band 里），不增加稳态开销。
     * montserrat_14 的 line_height 16；最长文案 CAL FAIL: MOVING 132.7 px + 15 px 字距 = 148 px。
     */
    s_tag_label = lv_label_create(parent);
    lv_obj_set_style_text_font(s_tag_label, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_tag_label, lv_color_hex(COL_TEXT), 0);
    lv_obj_set_style_text_letter_space(s_tag_label, TAG_LETTER_SPACE, 0);
    lv_obj_align(s_tag_label, LV_ALIGN_TOP_MID, 0, (int32_t)TAG_Y);
    lv_label_set_text(s_tag_label, s_tag_text);

    s_g_label = lv_label_create(parent);
    lv_obj_set_style_text_font(s_g_label, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(s_g_label, lv_color_hex(COL_WHITE), 0);
    lv_obj_align(s_g_label, LV_ALIGN_TOP_MID, 0, (int32_t)G_NUM_Y - 20);
    lv_label_set_text(s_g_label, "0.0 G");

    for (int i = 0; i < 6; i++) {
        s_seg_opa[i] = SEG_BASE;
        s_seg_target[i] = SEG_BASE;
    }

    if (!assets_build()) {
        printf("dash: prerender assets failed\n");
    }
}

/*
 * 路面几何自检串：拼进 main.c 那条每秒一次的统计日志里。
 * 板子刷完到底跑的是哪个版本、改的参数有没有进固件，看这一串就够了
 * （启动 banner 在串口 attach 之前经常被 CDC 缓冲冲掉，落在统计行里才稳）。
 */
const char *dash_scene_geom_str(void)
{
    static char s_geom[80];
    if (s_geom[0] == '\0') {
        snprintf(s_geom, sizeof(s_geom), "H=%.0f vis=%.0f off0=%.1f half=%.1f duty=%.3f",
                 (double)HORIZON_Y, (double)HORIZON_VIS_Y, (double)ROAD_OFF0,
                 (double)ROAD_HALF_BOT, (double)DASH_DUTY0);
    }
    return s_geom;
}

void dash_scene_set_tag(const char *text)
{
    if (text == NULL || s_tag_label == NULL) {
        return;
    }
    if (strncmp(s_tag_text, text, sizeof(s_tag_text) - 1) == 0) {
        return;
    }
    strncpy(s_tag_text, text, sizeof(s_tag_text) - 1);
    s_tag_text[sizeof(s_tag_text) - 1] = '\0';
    /* label_set 会先把旧文字的面积标脏再改字，避免新旧字叠影 */
    label_set(s_tag_label, s_tag_text, 2);
}

void dash_scene_tick(float dt, const dash_imu_frame_t *in)
{
    if (dt <= 0.0f) {
        dt = 0.016f;
    }
    s_t += dt;

    if (in != NULL) {
        /*
         * 真实六轴：感知层（dash_imu.c）已经做完重力补偿、单位换算和小信号死区，
         * 这里只负责"信号 -> 观感"的映射。拖影阈值 BLUR_ACCEL 的量纲是 G，
         * 曲率的分母 YAW_FULL 量纲是 dps，两条映射各自独立，不用互相重标。
         */
        s_ax = in->ax_g;
        s_ay = in->ay_g;
        s_yaw = in->yaw_dps;
        s_imu_sim = false;
    } else {
        /*
         * IMU 起不来：保持静止（0 加速度 / 0 横摆），顶栏由 app 显示 IMU SIM。
         * 旧版在这里画 0.55·sin 的合成信号，屏幕上道路左右摆、G 球来回晃，
         * 放在桌上也会被误认为"设备在动"——不再模拟行驶。
         */
        s_ax = 0.0f;
        s_ay = 0.0f;
        s_yaw = 0.0f;
        s_imu_sim = true;
    }
    s_speed = 1.0f + 0.90f * s_ax;

    /*
     * 纵向加速度 -> 运动模糊量（-0.25..1）：加速给正（标线拉伸 + 拖影变长变亮），
     * 刹车给一点负值（拖影收短，像速度落下来）。一阶跟随 BLUR_TAU，真 IMU 接进来
     * 以后噪声也不会把长度抖出来。注意这里只改"形状"，滚动速度仍由 s_speed 决定，
     * 所以标线块的移动特性没变。
     */
    {
        float tgt = s_ax >= 0.0f ? s_ax / BLUR_ACCEL : s_ax / BLUR_DECEL;
        if (tgt > 1.0f) {
            tgt = 1.0f;
        } else if (tgt < -0.25f) {
            tgt = -0.25f;
        }
        float kb = dt / BLUR_TAU;
        if (kb > 1.0f) {
            kb = 1.0f;
        }
        s_blur += (tgt - s_blur) * kb;
    }

    /*
     * 纵向加速度 -> 标线占空比（设计稿 markerStretch = 1 + 0.8A − 0.35B）：
     *   加速 0.8G → 0.467×1.64 = 0.77（拉长、间隙收窄到 0.2 格）
     *   刹车 0.6G → 0.467×0.79 = 0.37（压短、间隙张开到 0.5 格）
     * 拉长锚在近端，所以只有远端往上长 —— 屏上就是"近处那段先变长"。
     * 四个时间常数分开：拉长快（90ms）、松开慢（200ms），压短快（100ms）、
     * 回位稍慢（160ms），跟踩油门/刹车的力度感一致，不会一松就弹回去。
     */
    {
        const float A = s_ax > 0.0f ? s_ax : 0.0f;
        const float B = s_ax < 0.0f ? -s_ax : 0.0f;
        float tgt = DASH_DUTY0 * (1.0f + 0.80f * A - 0.35f * B);
        if (tgt > DASH_DUTY_MAX) {
            tgt = DASH_DUTY_MAX;
        } else if (tgt < DASH_DUTY_MIN) {
            tgt = DASH_DUTY_MIN;
        }
        float tau;
        if (tgt < DASH_DUTY0) {
            tau = DASH_BRAKE_TAU;               /* 往刹车方向压 */
        } else if (s_duty < DASH_DUTY0) {
            tau = DASH_RECOVER_TAU;             /* 从刹车回位 */
        } else {
            tau = (tgt > s_duty) ? DASH_STRETCH_TAU : DASH_RELEASE_TAU;
        }
        float kd = dt / tau;
        if (kd > 1.0f) {
            kd = 1.0f;
        }
        s_duty += (tgt - s_duty) * kd;
    }

    /*
     * 横摆 -> 曲率：一阶跟随，路面不会跟着信号瞬间"掰弯"。
     * s_yaw 右转为正、YAW_FULL 满舵，所以右转时 s_curve>0 -> 消失点右移 = 路向右弯。
     */
    {
        float k = dt / ROAD_CURVE_TAU;
        if (k > 1.0f) {
            k = 1.0f;
        }
        float tgt = s_yaw / YAW_FULL;
        if (tgt > 1.0f) {
            tgt = 1.0f;
        } else if (tgt < -1.0f) {
            tgt = -1.0f;
        }
        s_curve += (tgt - s_curve) * k;
    }

    /*
     * 标线流动：推进深度相位，一个周期 = 一个 DASH_P_Z。速率按"周期/秒"给
     * （DASH_HZ=3.0），换算到近端 ≈350 px/s；距离按 dt 积分，掉帧只会抖、不会慢。
     * 急刹时 s_speed 掉到 0.1，这里再兜一个下限，别把路面冻住。
     */
    if (!s_imu_sim) {
        float hz = DASH_HZ * s_speed;
        if (hz < 0.35f) {
            hz = 0.35f;
        }
        s_dash_ph += dt * hz;
        s_dash_ph -= floorf(s_dash_ph);
    }

    /*
     * 六段外环：同一条升余弦包络驱动，六段同相呼吸（不再按动力方向分配亮度 ——
     * 方向/强弱交给底部刻度与 G 球表达，外框只做"整圈一起呼吸"的装饰）。
     * 0.5-0.5·cos 就是呼吸灯的标准曲线：两端慢、中间快，不像三角波那样有折角。
     */
    {
        const float ph = 6.2831853f * s_t / SEG_BREATH_PERIOD;
        const lv_opa_t tgt = (lv_opa_t)(SEG_BASE + SEG_BREATH_AMP * (0.5f - 0.5f * cosf(ph)));
        for (int i = 0; i < 6; i++) {
            s_seg_target[i] = tgt;
        }
    }

    /*
     * 亮度只在变化 ≥6/255 时才真正标脏。S3..S6 落在每帧必刷的那条带里，改值
     * 顺带就刷到了；只有顶部的 S1/S2 要额外标一条 0..95 的带（约 90KB），
     * 所以用 6 一档把更新压到 10 次/秒左右 —— 一档 2.4% 亮度，看不出台阶。
     */
    for (int i = 0; i < 6; i++) {
        const int cur = (int)s_seg_opa[i];
        const int tgt = (int)s_seg_target[i];
        if (cur > tgt ? (cur - tgt) >= 6 : (tgt - cur) >= 6) {
            s_seg_opa[i] = s_seg_target[i];
            invalidate_seg(i);
        }
    }

    /*
     * 四方向的加速度 -> 点亮格数：0.1 G 一格，1.5 G 封顶。
     * 注意这里收的是"负荷"（加速度计），不是"转弯"——转弯由 s_yaw 驱动路面。
     * 所以左右两格反映的是真实侧向加速度（车上=过弯负荷），人体自己侧倾也会短暂点亮，
     * 这是加速度计无法区分倾斜与平移的固有限制，不是符号错。
     */
    s_dir[0] = s_ax > 0.0f ? s_ax : 0.0f;        /* 纵向加速（上） */
    s_dir[1] = s_ax < 0.0f ? -s_ax : 0.0f;       /* 纵向减速（下） */
    s_dir[2] = s_ay > 0.0f ? s_ay : 0.0f;        /* 向右加速（右） */
    s_dir[3] = s_ay < 0.0f ? -s_ay : 0.0f;       /* 向左加速（左） */

    for (int d = 0; d < 4; d++) {
        /*
         * 先扣掉 0.03 G 的死区：怠速/匀速时车身振动就有 0.02~0.04 G，步长减半后
         * 这点振动会一直点亮 1 格并来回跳。+0.01 是格边界上的回差。
         */
        const float v = s_dir[d] - TICK_DEAD;
        int n = v > 0.0f ? (int)((v + 0.01f) / TICK_G_STEP) : 0;
        if (n > TICK_MAX_N) {
            n = TICK_MAX_N;
        }
        if (n != (int)s_tick_drawn[d]) {
            s_tick_drawn[d] = (int8_t)n;
            invalidate_tick(d);
        }
    }

    /*
     * ACCEL / BRAKE 指示灯：和底部上下两个方向的刻度是同一个信号（s_ax），
     * 只是一个做成灯、一个做成格。
     *
     * 两个方向故意不对称（见 LBL_ACCEL_* 那段说明）：
     *   BRAKE  0.04G 立刻亮、回到 -0.02G 以上才灭；
     *   ACCEL  0.06G 连续 0.25s、且距上次制动满 0.6s 才亮，0.02G 以下才灭。
     * 这样"踩停瞬间车身回弹"不会再被误判成在给油，而正常起步/超车的加速
     * 仍是一踩就有。最短保持 LBL_HOLD_S 只负责防抖，不参与"要不要亮"的判断。
     * 只在状态真的翻转时标脏一次，运行期不占每帧预算。
     */
    {
        s_lbl_t += dt;

        /*
         * 加速的"连续时长"带迟滞：超过 0.06G 才累计，掉到 0.02G 以下才归零，
         * 中间那档保持不变 —— 已经确认的加速不会因为松一点油门就重新计时。
         */
        if (s_ax > LBL_ACCEL_ON) {
            s_acc_run += dt;
        } else if (s_ax < LBL_OFF) {
            s_acc_run = 0.0f;
        }
        s_brake_ago = (s_ax < -LBL_ON) ? 0.0f : (s_brake_ago + dt);

        const bool accel_ok = (s_acc_run >= LBL_ACCEL_RUN) && (s_brake_ago >= LBL_ACCEL_LOCK);

        int want = s_lbl_on;
        if (s_ax < -LBL_ON) {
            want = 1;                       /* 刹车优先且即时 */
        } else if (s_lbl_on == 1) {
            if (s_ax > -LBL_OFF) {
                want = -1;                  /* 松开刹车 */
            }
        } else if (s_lbl_on == 0) {
            if (s_ax < LBL_OFF || !accel_ok) {
                want = -1;                  /* 加速结束（或确认失效） */
            }
        } else if (accel_ok) {
            want = 0;
        }

        if (want != s_lbl_on && (s_lbl_on < 0 || s_lbl_t >= LBL_HOLD_S)) {
            s_lbl_on = want;
            s_lbl_t = 0.0f;
            for (int i = 0; i < 2; i++) {
                const lbl_spr_t *s = &s_lbl[i][0];
                if (s->canvas != NULL) {
                    band_push(s->ox, s->oy, s->ox + s->w - 1, s->oy + s->h - 1);
                }
            }
        }
    }

    /*
     * 每帧必刷的三块：地平线高光带、路面条带、仪表区。
     * 底部刻度只在自己点亮格数变化时由 invalidate_tick 标脏，不再每帧整条盖到屏底。
     *
     * 横向上全部按整页宽标脏，哪怕弯道把路面和高光推出去一半也不收窄：
     * 这块屏对非整页宽的窗口写入不可靠（会把元素写成半新半旧 = 抽动），
     * 而收窄省下的十几 KB 换不来这点风险。三条带会自己合并成一条，
     * 所以每帧的窗口形状是恒定的，跟转向无关。
     */
    band_push(0, (int32_t)HORIZON_VIS_Y - 32, SCREEN - 1, (int32_t)HORIZON_VIS_Y + 32);
    band_push(0, ROAD_TOP, SCREEN - 1, ROAD_DRAW_BOT);
    band_push(0, (int32_t)GAUGE_BAND_TOP, SCREEN - 1, (int32_t)GAUGE_BAND_BOT);

    const uint32_t now_ms = (uint32_t)(s_t * 1000.0f);
    if (now_ms - s_g_num_ms >= 500u) {
        s_g_num_ms = now_ms;
        char buf[16];
        const float g = sqrtf(s_ax * s_ax + s_ay * s_ay);
        snprintf(buf, sizeof(buf), "%.1f G", (double)g);
        label_set(s_g_label, buf, 6);
    }

    /* 每帧重置虚线旋转缓存（一帧里可能分多个脏区重画，同角度只重采样一次） */
    rot_reset();

    band_flush();
}

void dash_scene_take_stats(uint32_t *bytes, uint32_t *draw_us, uint32_t *rects,
                           uint32_t el_us[4])
{
    if (bytes) {
        *bytes = s_bytes;
    }
    if (draw_us) {
        *draw_us = s_draw_us;
    }
    if (rects) {
        *rects = s_rects;
    }
    if (el_us) {
        for (int i = 0; i < 4; i++) {
            el_us[i] = s_el_us[i];
        }
    }
    s_bytes = 0;
    s_draw_us = 0;
    s_rects = 0;
    for (int i = 0; i < 4; i++) {
        s_el_us[i] = 0;
    }
}
