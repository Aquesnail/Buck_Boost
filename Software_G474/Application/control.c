#include "control.h"
#include "stm32g4xx.h"
#include "tim.h"
#include "stm32g4xx_hal_tim.h"
#include "ui_data.h"
#include <stdint.h>
#include "adc.h"
#include "comp.h"
#include "dac.h"
#include <math.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846f
#endif
#define TWO_PI (2.0f * M_PI)
#define ADC_AVG10_SCALE (3.3f / 4095.0f / 10.0f)

#define CTRL_FC_HZ      500.0f   // 慢速遥测 LPF 截止频率 (Vin/Iin)
#define CTRL_VOUT_FC_HZ 2500.0f  // 电压外环反馈 LPF (远离 300~500Hz 穿越频率)
#define CTRL_IOUT_FC_HZ 2000.0f  // CC 外环反馈 LPF
#define DISP_AVG_N      1000     // 显示暴力平均样本数

// --- 低通滤波器 ---
typedef struct {
    float out;
    float alpha;
    uint8_t init;
} FirstOrderLPF_t;

void LPF_CalcAlpha(FirstOrderLPF_t *lpf, float fc_hz, float Ts) {
    float omega_T = TWO_PI * fc_hz * Ts;
    lpf->alpha = omega_T / (1.0f + omega_T);
}

float LPF_Update(FirstOrderLPF_t *lpf, float input) {
    if (lpf->init == 0) {
        lpf->out = input;
        lpf->init = 1;
    } else {
        lpf->out += lpf->alpha * (input - lpf->out);
    }
    return lpf->out;
}

// --- PI 参数结构体 ---
typedef struct {
    float kp;
    float ki;
    float integral;
} PI_Controller_t;

// --- 4开关统一硬件配置常量 ---
#define CC_DUTY_MAX       13599
#define REG_BUCK_MAX      12239   // Buck 最大 90% 占空比限制
#define REG_BOOST_MIN     1360    // Boost 最小 10% 占空比限制（留给自举电容充电）
#define REG_BOOST_MAX     12239   // Boost 最大 90% 占空比限制（留给关断窗口）
#define OVLP_DUTY_DELTA   680                                   // 单臂过渡行程 5%
#define ZONE1_BUCK_END    (REG_BUCK_MAX - OVLP_DUTY_DELTA)      // 11559
#define ZONE2_WIDTH       (OVLP_DUTY_DELTA * 2)                 // 1360
#define ZONE2_BOOST_START (ZONE1_BUCK_END + ZONE2_WIDTH)        // 12919
#define REG_UNIFIED_MAX   (ZONE2_BOOST_START + (REG_BOOST_MAX - (REG_BOOST_MIN + OVLP_DUTY_DELTA))) // 23118

// --- 环路控制器变量 ---
// --- 环路控制器变量 ---
/* 电压外环 PI: 目标穿越 f_cv ~ 395Hz @ Cout=1410uF, 零点 ~ 100Hz */
static PI_Controller_t v_pi = {3.5f, 2200.0f, 0.0f};

// 【修改】内环直接使用标准浮点 PI 结构体
typedef struct {
    float kp;
    float ki;
    float integral; 
} Float_PI_t;

/* 电流内环 PI: 目标穿越 f_ci ~ 4.6kHz @ Vin=8V (~6.9kHz @ 12V), 零点 ~ 990Hz */
static Float_PI_t i_float_ctrl = {0.45f, 2800.0f, 0.0f};

// 【修改】内外环隔离调试：直接定义内环浮点目标电流（安培）
// 你可以在运行调试时，通过仿真器直接修改这个值（例如改为 1.5f 代表恒流 1.5A）
static volatile float target_il_amps = 0.4f;

// --- 全局变量 ---
PowerMeas_t powerMeas = {0};
PowerMeas_t powerMeasDisp = {0};
PowerState_t powerState = {0};

#define ADC1_CH_NUM 2
#define ADC2_CH_NUM 4
#define BUF_DEPTH   4

volatile uint16_t adc_buffer1[ADC1_CH_NUM];
volatile uint16_t adc_buffer2[ADC2_CH_NUM * BUF_DEPTH];
float adc_voltages[6];

static const float Ts = 0.0001f; // 10kHz 外环采样周期
static FirstOrderLPF_t vout_lpf = {0, 0, 0};
static FirstOrderLPF_t vin_lpf = {0, 0, 0};
static FirstOrderLPF_t iin_lpf = {0, 0, 0};
static FirstOrderLPF_t il_lpf   = {0, 0, 0};
static FirstOrderLPF_t iout_lpf = {0, 0, 0};
static FirstOrderLPF_t il_rt_lpf = {0, 0, 0};

// 仅用于遥测/显示降采样的累加器
static uint32_t telemetry_csum0, telemetry_csum1;
static uint8_t telemetry_cnt;
static float measured_il, measured_iout;

static float disp_sum_vout, disp_sum_vin, disp_sum_iin;
static float disp_sum_iout, disp_sum_il, disp_sum_temp;
static uint16_t disp_avg_cnt;
static uint8_t ctrl_initialized = 0;
static uint32_t startup_counter = 0;
static uint8_t is_power_ready = 0;
static uint8_t uvlo_fault = 0;
#define VOUT_OVP_VOLTS     25.0f  // 临时升压测试 OVP 保护阈值 (V, 正常测试 10V 足够安全)
#define VOUT_OVP_DEBOUNCE  3      // 连续 3 次 (300us @ 10kHz)
static volatile uint8_t ovp_fault = 0;
static uint8_t ovp_debounce_cnt = 0;
#define IL_OCP_POS_AMPS    5.9f   // 正向电感过流保护 (A, 低于 6.6A 传感器饱和点)
#define IL_OCP_NEG_AMPS   (-4.0f) // 反向电感过流保护 (A, 防止倒灌失控)
#define IL_OCP_DEBOUNCE    3      // 连续 3 次 (30us @ 100kHz)
static volatile uint8_t ocp_fault = 0;
static uint8_t ocp_debounce_cnt = 0;
static volatile uint8_t hw_brk_fault = 0;
static uint8_t open_loop_enable = 0;

/* --- 片上 10kHz 单次预触发录波器 (1024 点 x 4 通道 float = 16KB RAM) ---
 * 通过 J-Link 后台写 scope_trig_dir (0=下降沿, 1=上升沿, 2=立即) 和 scope_arm=1 启动;
 * 录满后自动置 scope_done=1, 起点索引为 (scope_trig_idx + SCOPE_LEN - SCOPE_PRE_PTS) % SCOPE_LEN。
 */
#define SCOPE_LEN      1024U
#define SCOPE_PRE_PTS  200U
volatile float    scope_ch0[SCOPE_LEN];  // raw_vout (未滤波输出电压)
volatile float    scope_ch1[SCOPE_LEN];  // powerMeas.iout (输出电流)
volatile float    scope_ch2[SCOPE_LEN];  // measured_il (电感电流)
volatile float    scope_ch3[SCOPE_LEN];  // target_il_amps (内环目标电流)
volatile float    scope_trig_level = 0.7f;
volatile uint8_t  scope_trig_dir   = 1;  // 0=Iout下降沿, 1=Iout上升沿, 2=立即
volatile uint8_t  scope_arm        = 0;
volatile uint8_t  scope_done       = 0;
volatile uint8_t  scope_state      = 0;  // 0=空闲, 1=预采, 2=等触发, 3=后采
volatile uint32_t scope_trig_idx   = 0;
static uint32_t   scope_wr_idx     = 0;
static uint32_t   scope_cnt        = 0;
static float      scope_prev_iout  = 0.0f;

static inline void Scope_Record(float vout_raw, float iout, float il, float ti) {
    if (scope_arm) {
        scope_arm   = 0;
        scope_done  = 0;
        scope_wr_idx = 0;
        scope_cnt   = 0;
        scope_prev_iout = iout;
        scope_state = (scope_trig_dir == 2U) ? 3U : 1U;
        if (scope_state == 3U) scope_trig_idx = 0;
    }
    if (scope_state == 0U) return;

    scope_ch0[scope_wr_idx] = vout_raw;
    scope_ch1[scope_wr_idx] = iout;
    scope_ch2[scope_wr_idx] = il;
    scope_ch3[scope_wr_idx] = ti;

    if (scope_state == 1U) {
        if (++scope_cnt >= SCOPE_PRE_PTS) {
            scope_state = 2U;
        }
    } else if (scope_state == 2U) {
        uint8_t hit = 0U;
        if (scope_trig_dir == 1U && scope_prev_iout <= scope_trig_level && iout > scope_trig_level) {
            hit = 1U;
        } else if (scope_trig_dir == 0U && scope_prev_iout >= scope_trig_level && iout < scope_trig_level) {
            hit = 1U;
        }
        if (hit) {
            scope_trig_idx = scope_wr_idx;
            scope_cnt = 0U;
            scope_state = 3U;
        }
    } else {
        if (++scope_cnt >= (SCOPE_LEN - SCOPE_PRE_PTS)) {
            scope_state = 0U;
            scope_done  = 1U;
        }
    }

    scope_prev_iout = iout;
    if (++scope_wr_idx >= SCOPE_LEN) scope_wr_idx = 0U;
}

/* 传感器标定参数 (I = V_adc * K + B, 三路检流均为负斜率) */
#define Vout_K  11.9855f
#define Vout_B  0.0185f
#define Vin_K   12.0f
#define Vin_B   0.0465f
#define Iout_K  (-3.8488f)
#define Iout_B  6.0368f
#define Iin_K   (-3.7520f)
#define Iin_B   6.1924f
#define IL_K    (-4.0f)
#define IL_B    6.6f
#define ADC_TO_IL_K     ((3.3f / 4095.0f) * IL_K) // 合并后的斜率
#define ADC_TO_IL_B     (IL_B)                    // 截距

/* 硬件比较器刹车过流阈值 (经 DAC 内部基准喂给 COMP1/2/4 反相端) */
#define HW_OCP_IOUT_AMPS    5.5f     // COMP1 (PB1, DAC3_CH1) -> 输出过流刹车
#define HW_OCP_IIN_AMPS     5.8f     // COMP2 (PA7, DAC1_CH2) -> 输入过流刹车
#define HW_OCP_IL_AMPS      6.0f     // COMP4 (PB0, DAC3_CH2) -> 电感过流刹车

static uint32_t Current_To_DacCode(float amps, float k, float b) {
    float v_dac = (amps - b) / k;
    if (v_dac < 0.0f) v_dac = 0.0f;
    if (v_dac > 3.3f) v_dac = 3.3f;
    return (uint32_t)(v_dac * (4095.0f / 3.3f) + 0.5f);
}

static uint8_t HW_Break_Is_Active(void) {
    /* STM32G4 的 COMPx_CSR.VALUE (bit 30) 位于 POLARITY 反相之前，负斜率检流下 VALUE=0 表示过流 */
    return (HAL_COMP_GetOutputLevel(&hcomp1) == COMP_OUTPUT_LEVEL_LOW) ||
           (HAL_COMP_GetOutputLevel(&hcomp2) == COMP_OUTPUT_LEVEL_LOW) ||
           (HAL_COMP_GetOutputLevel(&hcomp4) == COMP_OUTPUT_LEVEL_LOW);
}

static void Hardware_Protection_Init(void) {
    uint32_t dac_iout = Current_To_DacCode(HW_OCP_IOUT_AMPS, Iout_K, Iout_B);
    uint32_t dac_iin  = Current_To_DacCode(HW_OCP_IIN_AMPS,  Iin_K,  Iin_B);
    uint32_t dac_il   = Current_To_DacCode(HW_OCP_IL_AMPS,   IL_K,   IL_B);

    HAL_DAC_SetValue(&hdac3, DAC_CHANNEL_1, DAC_ALIGN_12B_R, dac_iout); // COMP1_INM (Iout)
    HAL_DAC_SetValue(&hdac1, DAC_CHANNEL_2, DAC_ALIGN_12B_R, dac_iin);  // COMP2_INM (Iin)
    HAL_DAC_SetValue(&hdac3, DAC_CHANNEL_2, DAC_ALIGN_12B_R, dac_il);   // COMP4_INM (IL)

    HAL_DAC_Start(&hdac3, DAC_CHANNEL_1);
    HAL_DAC_Start(&hdac1, DAC_CHANNEL_2);
    HAL_DAC_Start(&hdac3, DAC_CHANNEL_2);
    HAL_Delay(1);

    HAL_COMP_Start(&hcomp1);
    HAL_COMP_Start(&hcomp2);
    HAL_COMP_Start(&hcomp4);
    HAL_Delay(1);

    if (!HW_Break_Is_Active()) {
        __HAL_TIM_CLEAR_FLAG(&htim8, TIM_FLAG_BREAK | TIM_FLAG_BREAK2);
    }
}
static volatile int32_t open_loop_ccr = 0;

/* 电压目标斜率限制: 1V/5ms = 200V/s */
#define SLEW_RATE_V_PER_S      200.0f
static float   target_v_slewed    = 0.0f;
static uint8_t slew_active_prev   = 0;

/* CC 注入模式: 电流外环 PI + 斜率限制 */
#define CC_SLEW_RATE_A_PER_S    100.0f   /* 0.5A/5ms = 100A/s */
static PI_Controller_t cc_pi           = {0.5f, 150.0f, 0.0f};
static float           target_i_slewed  = 0.0f;
static uint8_t         cc_mode_prev     = 0;

#define STARTUP_DELAY_MS    20.0f
#define STARTUP_DELAY_TICKS (uint32_t)(STARTUP_DELAY_MS / (Ts * 1000.0f))

void Control_Init(void) {
    Hardware_Protection_Init();
    HAL_ADC_Start_DMA(&hadc1, (uint32_t*)adc_buffer1, ADC1_CH_NUM);
    HAL_ADC_Start_DMA(&hadc2, (uint32_t*)adc_buffer2, ADC2_CH_NUM * BUF_DEPTH);
    __HAL_DMA_DISABLE_IT(hadc1.DMA_Handle, DMA_IT_HT);
    __HAL_DMA_DISABLE_IT(hadc2.DMA_Handle, DMA_IT_HT);
    powerState.target_v = 1.5f;
    powerState.target_i = 3.0f;
    /* Dither 模式下 CCRx 低 4 位为小数位；848 << 4 = 13568 靠近中心峰值 849，采得精确平均电感电流 */
    __HAL_TIM_SET_COMPARE(&htim8, TIM_CHANNEL_4, (848U << 4));
}

// --- 电流内环归一化：将 amp 误差线性映射到统一 CCR 域 ---
// 满量程 6.4A → REG_UNIFIED_MAX (23118)，PI 在归一化域内运算
#define CURRENT_FS_AMPS   6.4f
#define ERR_TO_CCR_GAIN   ((float)REG_UNIFIED_MAX / CURRENT_FS_AMPS)  // ≈ 3612

/**
  * @brief  连续单调三段式四开关占空比分发器 (两端零跳变，增益单调递增)
  *   Zone 1 [0,     11559]: Buck 0%  -> 85%, Boost 固定 10%   (M: 0     -> 0.944)
  *   Zone 2 (11559, 12919]: Buck 85% -> 90%, Boost 10% -> 15% (M: 0.944 -> 1.059)
  *   Zone 3 (12919, 23118]: Buck 固定 90%,   Boost 15% -> 90% (M: 1.059 -> 9.000)
  */
static inline void Drive_4Switch_Bridge(int32_t ccr_unified) {
    uint32_t buck_duty_q;
    uint32_t boost_duty_q;

    if (ccr_unified < 0)               ccr_unified = 0;
    if (ccr_unified > REG_UNIFIED_MAX) ccr_unified = REG_UNIFIED_MAX;

    if (ccr_unified <= ZONE1_BUCK_END) {
        buck_duty_q  = (uint32_t)ccr_unified;
        boost_duty_q = REG_BOOST_MIN;
    } else if (ccr_unified <= ZONE2_BOOST_START) {
        uint32_t local_offset = (uint32_t)(ccr_unified - ZONE1_BUCK_END);
        buck_duty_q  = ZONE1_BUCK_END + ((local_offset + 1U) >> 1);
        boost_duty_q = REG_BOOST_MIN  + (local_offset >> 1);
    } else {
        buck_duty_q  = REG_BUCK_MAX;
        boost_duty_q = (REG_BOOST_MIN + OVLP_DUTY_DELTA) + (uint32_t)(ccr_unified - ZONE2_BOOST_START);
    }

    uint32_t buck_ccr  = CC_DUTY_MAX - buck_duty_q;
    uint32_t boost_ccr = boost_duty_q;

    __HAL_TIM_SET_COMPARE(&htim8, TIM_CHANNEL_1, buck_ccr);
    __HAL_TIM_SET_COMPARE(&htim8, TIM_CHANNEL_3, boost_ccr);
}

void Power_Set_Safe_PWM(void) {
    __HAL_TIM_SET_COMPARE(&htim8, TIM_CHANNEL_1, CC_DUTY_MAX); // Buck 占空比 0%
    __HAL_TIM_SET_COMPARE(&htim8, TIM_CHANNEL_3, 0);           // Boost 占空比 0%
}

/**
  * @brief  进入开环测试模式，固定 ccr_unified 直接驱动四开关桥臂
  * @param  ccr_unified: 统一控制量，范围 0 ~ REG_UNIFIED_MAX (23118)
  *         0     = Buck 100% / Boost   0%
  *         11239 = Buck  90% / Boost  10% (纯Buck边界)
  *         12239 = Buck  90% / Boost  15% (纯Boost边界)
  *         23118 = Buck  90% / Boost 100%
  */
void Power_Set_OpenLoop_Duty(int32_t ccr_unified) {
    // 清零 PI 积分，防止切回闭环时 windup
    i_float_ctrl.integral = 0.0f;
    v_pi.integral = 0.0f;

    // 限幅
    if (ccr_unified > REG_UNIFIED_MAX) ccr_unified = REG_UNIFIED_MAX;
    if (ccr_unified < 0)              ccr_unified = 0;

    open_loop_ccr = ccr_unified;
    open_loop_enable = 1;
}

/**
  * @brief  退出开环测试模式，恢复正常闭环控制
  * @note   退出后需等待软启动延时 (STARTUP_DELAY_MS) 才会重新使能功率输出
  */
void Power_Exit_OpenLoop(void) {
    open_loop_enable = 0;
    Power_Set_Safe_PWM();
    // 触发软启动流程重置
    startup_counter = 0;
    is_power_ready = 0;
}

/**
  * @brief  电流内环 - 运行在 100kHz 中断 (由 ADC 触发)
  * @note   误差归一化到 CCR 域后再进 PI，KP/KI 量纲统一、参数直观
  */
void control_current(void) {
    // 1. 读取单次 12 位电感电流 ADC 原始值
 //   HAL_GPIO_WritePin(GPIOB,GPIO_PIN_3,GPIO_PIN_SET);
    uint16_t raw_il_adc = adc_buffer1[0];

    float raw_il_amps = (float)raw_il_adc * ADC_TO_IL_K + ADC_TO_IL_B;
    // 2. FMA 单周期换算为物理电流 (安培)
    float current_il_amps = LPF_Update(&il_rt_lpf, raw_il_amps);

    // 3. 遥测累加 (供外环 LPF 和显示降采样使用)
    telemetry_csum0 += raw_il_adc;
    telemetry_csum1 += adc_buffer1[1];
    telemetry_cnt++;

    // 开环测试模式: 跳过 PI，仍保留 OVP 过压保护防止 Boost 飞压
    if (open_loop_enable) {
        if (ovp_fault) {
            Power_Set_Safe_PWM();
            return;
        }
        Drive_4Switch_Bridge(open_loop_ccr);
        return;
    }

    // 用户关闭输出
    if (!powerState.output_en) {
        ocp_fault = 0;
        ocp_debounce_cnt = 0;
        i_float_ctrl.integral = 0.0f;
        Power_Set_Safe_PWM();
        return;
    }

    // 双向电感软件过流保护 (30us 防抖锁存)
    if (raw_il_amps > IL_OCP_POS_AMPS || raw_il_amps < IL_OCP_NEG_AMPS) {
        if (++ocp_debounce_cnt >= IL_OCP_DEBOUNCE) {
            ocp_fault = 1;
            ocp_debounce_cnt = IL_OCP_DEBOUNCE;
        }
    } else {
        ocp_debounce_cnt = 0;
    }

    if (!is_power_ready || uvlo_fault || ovp_fault || ocp_fault || hw_brk_fault) {
        i_float_ctrl.integral = 0.0f;
        Power_Set_Safe_PWM();
        return;
    }

    // 4. 物理误差 (安培) → 归一化到 CCR 计数域
    //    err_i > 0 → 电流不足 → PI 增大占空比
    float err_i = target_il_amps - current_il_amps;
    float err_norm = err_i * ERR_TO_CCR_GAIN;

    // 5. 浮点 PI 核心 (Ts = 10μs, 归一化域) + 条件积分抗饱和
    float p_term = i_float_ctrl.kp * err_norm;
    float total_pre = p_term + i_float_ctrl.integral;
    if (!((total_pre >= (float)REG_UNIFIED_MAX && err_norm > 0.0f) ||
          (total_pre <= 0.0f && err_norm < 0.0f))) {
        i_float_ctrl.integral += i_float_ctrl.ki * err_norm * 0.00001f;
        if (i_float_ctrl.integral > (float)REG_UNIFIED_MAX) i_float_ctrl.integral = (float)REG_UNIFIED_MAX;
        if (i_float_ctrl.integral < 0.0f)                   i_float_ctrl.integral = 0.0f;
    }

    // 总输出 = P项 + I项 (已在 CCR 域)
    float total_out = p_term + i_float_ctrl.integral;

    // 统一控制量限幅
    if (total_out > REG_UNIFIED_MAX) total_out = (float)REG_UNIFIED_MAX;
    if (total_out < 0.0f)            total_out = 0.0f;

    // 6. 分发到四开关 PWM
    Drive_4Switch_Bridge((int32_t)total_out);
//    HAL_GPIO_WritePin(GPIOB,GPIO_PIN_3,GPIO_PIN_RESET);
}

void Control_Tick_Hook(void);
void control_voltage(void) {
    HAL_GPIO_WritePin(GPIOB,GPIO_PIN_3,GPIO_PIN_SET);
    // ADC2 数据更新 (全部 4 帧 DMA 求平均，同时除硬件 4x 过采样系数)
    const float adc2_scale = (3.3f / 4095.0f) / (float)(BUF_DEPTH * 4);
    uint32_t sum0 = 0, sum1 = 0, sum2 = 0, sum3 = 0;
    for (uint32_t f = 0; f < BUF_DEPTH; f++) {
        uint32_t base = f * ADC2_CH_NUM;
        sum0 += adc_buffer2[base + 0];
        sum1 += adc_buffer2[base + 1];
        sum2 += adc_buffer2[base + 2];
        sum3 += adc_buffer2[base + 3];
    }
    adc_voltages[2] = (float)sum0 * adc2_scale;
    adc_voltages[3] = (float)sum1 * adc2_scale;
    adc_voltages[4] = (float)sum2 * adc2_scale;
    adc_voltages[5] = (float)sum3 * adc2_scale;

    Control_Tick_Hook();
    HAL_GPIO_WritePin(GPIOB,GPIO_PIN_3,GPIO_PIN_RESET);
}

void HAL_ADC_ErrorCallback(ADC_HandleTypeDef *hadc) {
    if (hadc->Instance == ADC2) {
        (void)HAL_ADC_GetError(hadc);
    }
}

/**
  * @brief  电压外环 - 运行在 10kHz (主控制 Tick)
  */
void Control_Tick_Hook(void) {
    // 1. 初始化
    if (!ctrl_initialized) {
        LPF_CalcAlpha(&vout_lpf, CTRL_VOUT_FC_HZ, Ts);
        LPF_CalcAlpha(&vin_lpf,  CTRL_FC_HZ, Ts);
        LPF_CalcAlpha(&iin_lpf,  CTRL_FC_HZ, Ts);
        LPF_CalcAlpha(&il_lpf,   2000.0f, Ts);
        LPF_CalcAlpha(&iout_lpf, CTRL_IOUT_FC_HZ, Ts);
        LPF_CalcAlpha(&il_rt_lpf,30000.0f, 0.00001f); // 电流快速路径更高的截止频率
        ctrl_initialized = 1;
    }



    // 2. 遥测降采样计算 (原电流环移过来的 10 次后台平均，不阻碍 100kHz 实时控制)
    if (telemetry_cnt >= 10) {
        float avg_il_raw   = (float)telemetry_csum0 / telemetry_cnt;
        float avg_iout_raw = (float)telemetry_csum1 / telemetry_cnt;
        measured_il   = LPF_Update(&il_lpf,   avg_il_raw * (3.3f / 4095.0f)) * IL_K + IL_B;
        measured_iout = LPF_Update(&iout_lpf, avg_iout_raw * (3.3f / 4095.0f)) * Iout_K + Iout_B;
        
        telemetry_csum0 = 0;
        telemetry_csum1 = 0;
        telemetry_cnt = 0;
    }

    // 3. 换算物理量到 powerMeas
    powerMeas.temp = adc_voltages[5];
    powerMeas.inductor_i = measured_il;
    powerMeas.iout = measured_iout;

    float raw_vout = adc_voltages[2] * Vout_K + Vout_B;
    float raw_vin  = adc_voltages[4] * Vin_K + Vin_B;
    float raw_iin  = adc_voltages[3] * Iin_K + Iin_B;
    powerMeas.vout = LPF_Update(&vout_lpf, raw_vout);
    powerMeas.vin  = LPF_Update(&vin_lpf, raw_vin);
    powerMeas.iin  = LPF_Update(&iin_lpf, raw_iin);

    // [保留你原汁原味的暴力显示平均数据逻辑]
    disp_sum_vout += raw_vout;
    disp_sum_vin  += raw_vin;
    disp_sum_iin  += raw_iin;
    disp_sum_il   += measured_il;
    disp_sum_iout += measured_iout;
    disp_sum_temp += adc_voltages[5];

    if (++disp_avg_cnt >= DISP_AVG_N) {
        powerMeasDisp.vout       = disp_sum_vout / DISP_AVG_N;
        powerMeasDisp.vin        = disp_sum_vin  / DISP_AVG_N;
        powerMeasDisp.iin        = disp_sum_iin  / DISP_AVG_N;
        powerMeasDisp.iout       = disp_sum_iout / DISP_AVG_N;
        powerMeasDisp.inductor_i = disp_sum_il   / DISP_AVG_N;
        powerMeasDisp.temp       = disp_sum_temp / DISP_AVG_N;
        disp_sum_vout = 0.0f; disp_sum_vin = 0.0f; disp_sum_iin = 0.0f;
        disp_sum_iout = 0.0f; disp_sum_il = 0.0f; disp_sum_temp = 0.0f;
        disp_avg_cnt  = 0;
    }

    // 4. UVLO 欠压保护
    if (!uvlo_fault) {
        if (powerMeas.vin < 5.0f) uvlo_fault = 1;
    } else {
        if (powerMeas.vin > 6.0f) {
            uvlo_fault = 0;
            startup_counter = 0;
            is_power_ready = 0;
            v_pi.integral = 0.0f;
        }
    }

    // 4b. 输出过压保护 (OVP, 使用未滤波 raw_vout 防止 Boost 失控飞压)
    if (!ovp_fault) {
        if (raw_vout > VOUT_OVP_VOLTS) {
            if (++ovp_debounce_cnt >= VOUT_OVP_DEBOUNCE) {
                ovp_fault = 1;
                ovp_debounce_cnt = VOUT_OVP_DEBOUNCE;
            }
        } else {
            ovp_debounce_cnt = 0;
        }
    } else if (!powerState.output_en && raw_vout < (VOUT_OVP_VOLTS - 2.0f)) {
        ovp_fault = 0;
        ovp_debounce_cnt = 0;
    }

    // 4c. 监控 TIM8 硬件刹车状态 (COMP1/2/4 触发后 MOE 被硬件拉低)
    if (__HAL_TIM_GET_FLAG(&htim8, TIM_FLAG_BREAK | TIM_FLAG_BREAK2) ||
        ((htim8.Instance->BDTR & TIM_BDTR_MOE) == 0U)) {
        hw_brk_fault = 1;
    }

    if (!powerState.output_en && !HW_Break_Is_Active()) {
        hw_brk_fault = 0;
        __HAL_TIM_CLEAR_FLAG(&htim8, TIM_FLAG_BREAK | TIM_FLAG_BREAK2);
        __HAL_TIM_MOE_ENABLE(&htim8);
    }

    if (uvlo_fault || ovp_fault || ocp_fault || hw_brk_fault) {
        v_pi.integral = 0.0f;
        cc_pi.integral = 0.0f;
        target_il_amps = 0.0f;
        Power_Set_Safe_PWM();
        return;
    }

    // 5. 软启动与预准备
    if (startup_counter < STARTUP_DELAY_TICKS) {
        startup_counter++;
        Power_Set_Safe_PWM();
        v_pi.integral = 0.0f;
        is_power_ready = 0;
        return;
    } else {
        is_power_ready = 1;
    }

    // ==========================================
    // 6. 统一外环：CV 恒压 / CC 恒流注入（对称架构）
    // ==========================================

    // 6a. 模式切换检测：清零目标 PI，从当前实测值开始爬升
    if (powerState.cc_mode != cc_mode_prev) {
        if (powerState.cc_mode) {
            /* CV → CC：清零 CC PI，从当前 Iout 开始爬升 */
            cc_pi.integral   = 0.0f;
            target_i_slewed  = powerMeas.iout;
            slew_active_prev = 0;   /* 标记 CV slew 需要重新初始化 */
        } else {
            /* CC → CV：清零 CV PI，从当前 Vout 开始爬升 */
            v_pi.integral    = 0.0f;
            target_v_slewed  = powerMeas.vout;
        }
        cc_mode_prev = powerState.cc_mode;
    }

    float target_i_amps;

    if (powerState.cc_mode) {
        // ==========================================
        // CC 注入模式：电流外环调节 Iout → target_i
        //               target_v 作为合规电压上限
        // ==========================================

        /* CC 电流目标斜率限制 (0.5A/5ms = 100A/s) */
        {
            uint8_t cc_active = (is_power_ready && !uvlo_fault && powerState.output_en);

            if (!cc_active) {
                target_i_slewed = powerMeas.iout;
            } else {
                float step_max = CC_SLEW_RATE_A_PER_S * Ts;  /* 100 * 0.0001 = 0.01A/tick */
                float diff = powerState.target_i - target_i_slewed;
                if (diff > step_max) {
                    target_i_slewed += step_max;
                } else if (diff < -step_max) {
                    target_i_slewed -= step_max;
                } else {
                    target_i_slewed = powerState.target_i;
                }
            }
        }

        /* CC 电流 PI 外环 */
        float err_i = target_i_slewed - powerMeas.iout;
        cc_pi.integral += cc_pi.ki * err_i * Ts;
        if (cc_pi.integral > 6.5f)  cc_pi.integral = 6.5f;
        if (cc_pi.integral < -0.5f) cc_pi.integral = -0.5f;

        target_i_amps = (cc_pi.kp * err_i) + cc_pi.integral;

        /* 电压合规上限：Vout 超过 target_v 时压低电流 + 反饱和 */
        float err_vlim = powerMeas.vout - powerState.target_v;
        if (err_vlim > 0.0f) {
            target_i_amps -= 2.0f * err_vlim;   /* 2A/V 增益，足够压制 PI */
            /* 反饱和：电压限制激活时，钳位 PI 积分，防止对抗 */
            if (target_i_amps < 0.0f) {
                target_i_amps    = 0.0f;
                cc_pi.integral   = 0.0f;
            } else if (cc_pi.integral > target_i_amps) {
                cc_pi.integral   = target_i_amps;
            }
        }

    } else {
        // ==========================================
        // CV 恒压模式：电压外环调节 Vout → target_v
        //               target_i 作为过流限制
        // ==========================================

        /* 电压目标斜率限制 (1V/5ms = 200V/s) */
        {
            uint8_t slew_active = (is_power_ready && !uvlo_fault && powerState.output_en);

            if (!slew_active) {
                target_v_slewed = powerMeas.vout;
            } else if (!slew_active_prev) {
                target_v_slewed = powerMeas.vout;
            } else {
                float step_max = SLEW_RATE_V_PER_S * Ts;
                float diff = powerState.target_v - target_v_slewed;
                if (diff > step_max) {
                    target_v_slewed += step_max;
                } else if (diff < -step_max) {
                    target_v_slewed -= step_max;
                } else {
                    target_v_slewed = powerState.target_v;
                }
            }
            slew_active_prev = slew_active;
        }

        float err_v = target_v_slewed - powerMeas.vout;
        v_pi.integral += v_pi.ki * err_v * Ts;
        if (v_pi.integral > 5.5f)  v_pi.integral = 5.5f;
        if (v_pi.integral < -0.5f) v_pi.integral = -0.5f;

        target_i_amps = (v_pi.kp * err_v) + v_pi.integral;

        /* 恒流限制：Iout 超过 target_i 时压低电流 */
        float err_cc = powerMeas.iout - powerState.target_i;
        if (err_cc > 0.0f) {
            target_i_amps -= 0.5f * err_cc;
        }
    }

    // 物理电流总限幅安全护栏 (-0.5A ~ 5.5A: 允许小负电流防止空载直通死锁，上限低于 6.6A 传感器饱和点)
    if (target_i_amps > 5.5f)  target_i_amps = 5.5f;
    if (target_i_amps < -0.5f) target_i_amps = -0.5f;

    // ==========================================
    // 7. 【关键多环无缝对接】：物理电流 (A) -> 12位单次 ADC 目标值
    // ==========================================
    // 根据你传感器的反向公式反推: Amps = V_adc * IL_K + IL_B
    // V_adc = (Amps - IL_B) / IL_K
    // 代入 IL_K = -4.0f, IL_B = 6.6f  =>  V_adc = (6.6f - Amps) * 0.25f
    float target_v_adc = (6.6f - target_i_amps) * 0.25f;
    
    // 将 0~3.3V 映射到 12位单次 ADC 整数范围 (0~4095)
    int32_t adc_target = (int32_t)(target_v_adc * (4095.0f / 3.3f));
    
    // 安全边界截断
    if (adc_target > 4095) adc_target = 4095;
    if (adc_target < 0)    adc_target = 0;

    // 电压外环 → 电流内环目标值 (物理安培)
    target_il_amps = target_i_amps;

    // 8. 片上 10kHz 录波采样 (空闲时仅 2 次字节判断, ~30ns)
    Scope_Record(raw_vout, powerMeas.iout, measured_il, target_il_amps);
}