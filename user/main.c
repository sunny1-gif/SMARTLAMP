#include "stm32f10x.h"
#include "oled.h"
#include "si2c.h"
#include "delay.h"
#include "usart.h"
#include <string.h>

#define DHT_PIN GPIO_Pin_5
#define DHT_READ() GPIO_ReadInputDataBit(GPIOA, DHT_PIN)

#include "stm32f10x_flash.h"

static void LampMemory_Load(uint8_t *power,
                             uint8_t *mode,
                             uint16_t *brightness);

static void LampMemory_Task(uint8_t power,
                             uint8_t mode,
                             uint16_t brightness);

static void Voice_USART2_Init(void);




/* DHT11 最近一次读取的结果 */
static uint8_t room_temp = 0;
static uint8_t room_humi = 0;
static uint8_t dht_ready = 0;

static void DHT11_Init(void);
static uint8_t DHT11_WaitEnd(BitAction level);
static uint8_t DHT11_Read(uint8_t *temp, uint8_t *humi);

static uint8_t RTC_ReadTime(uint8_t *hour,
                            uint8_t *minute,
                            uint8_t *second);
static void Pot_Init(void);
static uint16_t Pot_Read(void);

/* 0：正常显示，1：调整小时，2：调整分钟 */
static uint8_t time_edit_mode = 0;
static uint8_t time_edit_hour = 0;
static uint8_t time_edit_minute = 0;

static void RTC_WriteReg(uint8_t address, uint8_t value);

static void Lamp_Show(uint8_t power,
                      uint8_t mode,
                      uint16_t brightness);



static void Key_Delay(void)
{
    volatile uint32_t i;

    for (i = 0; i < 100000; i++)
    {
    }
}

/* 初始化两路 PWM */
static void PWM_Init(void)
{
    GPIO_InitTypeDef gpio;
    TIM_TimeBaseInitTypeDef timer;
    TIM_OCInitTypeDef pwm;
    RCC_ClocksTypeDef clocks;
    uint32_t timer_clock;

    /* 开启 GPIOA 和 TIM2 时钟 */
    RCC_APB2PeriphClockCmd(RCC_APB2Periph_GPIOA, ENABLE);
    RCC_APB1PeriphClockCmd(RCC_APB1Periph_TIM2, ENABLE);

    /* PA0、PA1 改为复用推挽输出，由定时器控制 */
    gpio.GPIO_Pin = GPIO_Pin_0 | GPIO_Pin_1;
    gpio.GPIO_Mode = GPIO_Mode_AF_PP;
    gpio.GPIO_Speed = GPIO_Speed_2MHz;
    GPIO_Init(GPIOA, &gpio);

    /* 计算 TIM2 的时钟频率 */
    RCC_GetClocksFreq(&clocks);
    timer_clock = clocks.PCLK1_Frequency;

    /* APB1 分频不为 1 时，定时器时钟为 PCLK1 的两倍 */
    if (clocks.PCLK1_Frequency != clocks.HCLK_Frequency)
    {
        timer_clock *= 2;
    }

    /* 计数频率 1 MHz，每 1000 次计数一个周期：PWM 为 1 kHz */
    TIM_TimeBaseStructInit(&timer);
    timer.TIM_Prescaler = (uint16_t)(timer_clock / 1000000 - 1);
    timer.TIM_Period = 1000 - 1;
    timer.TIM_CounterMode = TIM_CounterMode_Up;
    TIM_TimeBaseInit(TIM2, &timer);

    /* 配置 PWM 模式，两路初始均关闭 */
    TIM_OCStructInit(&pwm);
    pwm.TIM_OCMode = TIM_OCMode_PWM1;
    pwm.TIM_OutputState = TIM_OutputState_Enable;
    pwm.TIM_OCPolarity = TIM_OCPolarity_High;
    pwm.TIM_Pulse = 0;

    TIM_OC1Init(TIM2, &pwm);
    TIM_OC2Init(TIM2, &pwm);

    TIM_OC1PreloadConfig(TIM2, TIM_OCPreload_Enable);
    TIM_OC2PreloadConfig(TIM2, TIM_OCPreload_Enable);
    TIM_ARRPreloadConfig(TIM2, ENABLE);

    TIM_Cmd(TIM2, ENABLE);
}

/* 根据模式和亮度，设置两路输出 */
static void Light_Set(uint8_t mode, uint16_t brightness)
{
    if (mode == 0)
    {
        TIM_SetCompare1(TIM2, brightness);  // PA0 暖光
        TIM_SetCompare2(TIM2, 0);           // PA1 关闭
    }
    else
    {
        TIM_SetCompare1(TIM2, 0);           // PA0 关闭
        TIM_SetCompare2(TIM2, brightness);  // PA1 冷光
    }
}

/* 软件 I2C 的接线配置 */
static SI2C_TypeDef oled_i2c = {
    GPIOB, GPIO_Pin_6,  // SCL
    GPIOB, GPIO_Pin_7   // SDA
};

/* OLED 对象，使用静态变量，初始内容自动清零 */
static OLED_TypeDef screen;

/* 将 OLED 的发送请求转交给软件 I2C */
static int Screen_Write(uint8_t addr,
                        const uint8_t *data,
                        uint16_t size)
{
    return My_SI2C_SendBytes(&oled_i2c, addr, data, size);
}

/* 初始化屏幕并显示文字，返回 0 表示成功 */
static int Screen_Init(void)
{
    OLED_InitTypeDef config;
    volatile uint32_t i;
    int result;

    My_SI2C_Init(&oled_i2c);

    /* 简单上电等待，不是精确计时 */
    for (i = 0; i < 1000000; i++)
    {
    }

    config.i2c_write_cb = Screen_Write;

    result = OLED_Init(&screen, &config);

    if (result != 0)
    {
        return result;
    }

    OLED_Clear(&screen);

    /* 使用文本区域，让驱动自动设置文字基线 */
    OLED_StartTextRegion(&screen, 0, 0, 128, 64);
    OLED_DrawString(&screen, "SMART LAMP");
    OLED_StopTextRegion(&screen);

    /* 把缓冲区中的文字真正发送到屏幕 */
    return OLED_SendBuffer(&screen);
}

static void Screen_Update(uint8_t power,
                          uint8_t mode,
                          uint16_t brightness)
{
    uint8_t hour, minute, second;

    OLED_Clear(&screen);

    /* 第一行：时间 */
    OLED_StartTextRegion(&screen, 0, 0, 128, 16);

    if (RTC_ReadTime(&hour, &minute, &second))
    {
        OLED_Printf(&screen, "%02u:%02u:%02u",
                    (unsigned int)hour,
                    (unsigned int)minute,
                    (unsigned int)second);
    }
    else
    {
        OLED_DrawString(&screen, "RTC ERROR");
    }

    OLED_StopTextRegion(&screen);

    /* 第二行：开关和冷暖光 */
    OLED_StartTextRegion(&screen, 0, 16, 128, 16);

    OLED_Printf(&screen, "%s / %s",
                power ? "ON" : "OFF",
                mode ? "COOL" : "WARM");

    OLED_StopTextRegion(&screen);

    /* 第三行：亮度档位 */
    OLED_StartTextRegion(&screen, 0, 32, 128, 16);

    OLED_Printf(&screen, "LEVEL: %u%%",
            (unsigned int)(brightness / 10));

    OLED_StopTextRegion(&screen);

    /* 第四行：温湿度 */
    OLED_StartTextRegion(&screen, 0, 48, 128, 16);

    if (dht_ready == 1)
    {
        OLED_Printf(&screen, "T:%uC H:%u%%",
                    (unsigned int)room_temp,
                    (unsigned int)room_humi);
    }
    else
    {
        OLED_Printf(&screen, "DHT ERR:%u",
                    (unsigned int)dht_ready);
    }

    OLED_StopTextRegion(&screen);

    /* 将四行内容一起发送到屏幕 */
    OLED_SendBuffer(&screen);
} /* Screen_Update 函数到这里结束 */


/* DS1302：CLK=PB12，DAT=PB13，RST=PB14 */

#define RTC_CLK(v) GPIO_WriteBit(GPIOB, GPIO_Pin_12, \
                                (v) ? Bit_SET : Bit_RESET)
#define RTC_DAT(v) GPIO_WriteBit(GPIOB, GPIO_Pin_13, \
                                (v) ? Bit_SET : Bit_RESET)
#define RTC_RST(v) GPIO_WriteBit(GPIOB, GPIO_Pin_14, \
                                (v) ? Bit_SET : Bit_RESET)

/* 通信间隔：只用于降低通信速度，不用于走时 */
static void RTC_Wait(void)
{
    volatile uint32_t i;

    for (i = 0; i < 200; i++)
    {
    }
}

/* DAT 是双向引脚，需要切换输入和输出 */
static void RTC_DataMode(uint8_t output)
{
    GPIO_InitTypeDef gpio;

    gpio.GPIO_Pin = GPIO_Pin_13;
    gpio.GPIO_Speed = GPIO_Speed_2MHz;
    gpio.GPIO_Mode = output ? GPIO_Mode_Out_PP
                            : GPIO_Mode_IN_FLOATING;
    GPIO_Init(GPIOB, &gpio);
}

/* DS1302 从最低位开始传输；结束时 CLK 保持高电平 */
static void RTC_SendByte(uint8_t value)
{
    uint8_t i;

    for (i = 0; i < 8; i++)
    {
        RTC_CLK(0);
        RTC_DAT(value & 0x01);
        RTC_Wait();

        RTC_CLK(1);
        RTC_Wait();

        value >>= 1;
    }
}

static void RTC_WriteReg(uint8_t address, uint8_t value)
{
    RTC_RST(0);
    RTC_CLK(0);
    RTC_DataMode(1);

    RTC_RST(1);
    RTC_Wait();

    RTC_SendByte(address);
    RTC_SendByte(value);

    RTC_RST(0);
    RTC_Wait();
    RTC_CLK(0);
    RTC_DataMode(0);
}

static uint8_t RTC_ReadReg(uint8_t address)
{
    uint8_t i;
    uint8_t value = 0;

    RTC_RST(0);
    RTC_CLK(0);
    RTC_DataMode(1);

    RTC_RST(1);
    RTC_Wait();

    RTC_SendByte(address);

    /* 在读数据的第一个下降沿前释放 DAT */
    RTC_DataMode(0);

    for (i = 0; i < 8; i++)
    {
        RTC_CLK(0);
        RTC_Wait();

        if (GPIO_ReadInputDataBit(GPIOB, GPIO_Pin_13) == Bit_SET)
        {
            value |= (uint8_t)(1U << i);
        }

        RTC_CLK(1);
        RTC_Wait();
    }

    RTC_RST(0);
    RTC_Wait();
    RTC_CLK(0);

    return value;
}

/* 返回 1 表示读取正常，0 表示读数异常 */
static uint8_t RTC_ReadTime(uint8_t *hour,
                            uint8_t *minute,
                            uint8_t *second)
{
    uint8_t s1, s2, m, h;
    uint8_t retry;

    /* 避免刚好跨秒时，时分秒不对应 */
    for (retry = 0; retry < 3; retry++)
    {
        s1 = RTC_ReadReg(0x81);
        m  = RTC_ReadReg(0x83);
        h  = RTC_ReadReg(0x85);
        s2 = RTC_ReadReg(0x81);

        if (s1 == s2)
        {
            break;
        }
    }

    if (retry == 3)
    {
        return 0;
    }

    /* 检查秒、分的 BCD 格式和范围 */
    if ((s1 & 0x80) ||
        (s1 & 0x0F) > 9 ||
        ((s1 >> 4) & 0x07) > 5 ||
        (m & 0x80) ||
        (m & 0x0F) > 9 ||
        ((m >> 4) & 0x07) > 5)
    {
        return 0;
    }

    *second = ((s1 >> 4) & 0x07) * 10 + (s1 & 0x0F);
    *minute = ((m >> 4) & 0x07) * 10 + (m & 0x0F);

    if (h & 0x80)  /* 12 小时制 */
    {
        uint8_t hour12;

        if ((h & 0x40) || (h & 0x0F) > 9)
        {
            return 0;
        }

        hour12 = ((h >> 4) & 0x01) * 10 + (h & 0x0F);

        if (hour12 < 1 || hour12 > 12)
        {
            return 0;
        }

        *hour = hour12 % 12;

        if (h & 0x20)  /* 下午 */
        {
            *hour += 12;
        }
    }
    else           /* 24 小时制 */
    {
        if ((h & 0x40) || (h & 0x0F) > 9)
        {
            return 0;
        }

        *hour = ((h >> 4) & 0x03) * 10 + (h & 0x0F);

        if (*hour > 23)
        {
            return 0;
        }
    }

    return 1;
}

static void RTC_Init(void)
{
    GPIO_InitTypeDef gpio;
    uint8_t seconds;

    RCC_APB2PeriphClockCmd(RCC_APB2Periph_GPIOB, ENABLE);

    /* 先设置输出值，再配置引脚 */
    RTC_RST(0);
    RTC_CLK(0);

    gpio.GPIO_Pin = GPIO_Pin_12 | GPIO_Pin_14;
    gpio.GPIO_Mode = GPIO_Mode_Out_PP;
    gpio.GPIO_Speed = GPIO_Speed_2MHz;
    GPIO_Init(GPIOB, &gpio);

    RTC_DataMode(0);

    RTC_WriteReg(0x8E, 0x00);  /* 关闭写保护 */
    RTC_WriteReg(0x90, 0x00);  /* 关闭涓流充电，适配 CR2032 */

    seconds = RTC_ReadReg(0x81);

    /* CH=1 表示停振；仅在停振时从 00 秒开始 */
    if (seconds & 0x80)
    {
        RTC_WriteReg(0x80, 0x00);
    }

  /* 临时设置初始时间：12:00:00，24小时制 */
RTC_WriteReg(0x84, 0x12);  /* 小时 */
RTC_WriteReg(0x82, 0x00);  /* 分钟 */
RTC_WriteReg(0x80, 0x00);  /* 秒，同时启动走时 */

RTC_WriteReg(0x8E, 0x80);  /* 恢复写保护 */
}

/* 返回 0~59；255 表示读数异常 */
static uint8_t RTC_ReadSecond(void)
{
    uint8_t raw = RTC_ReadReg(0x81);

    if ((raw & 0x80) ||
        ((raw & 0x0F) > 9) ||
        (((raw >> 4) & 0x07) > 5))
    {
        return 255;
    }

    return (uint8_t)(((raw >> 4) & 0x07) * 10
                     + (raw & 0x0F));
}

/* DHT11 数据引脚：PA5 */


#define DHT_READ() \
    GPIO_ReadInputDataBit(GPIOA, DHT_PIN)

static void Bluetooth_USART1_Init(void)
{
    GPIO_InitTypeDef gpio;
    USART_InitTypeDef usart;

    RCC_APB2PeriphClockCmd(RCC_APB2Periph_GPIOA |
                           RCC_APB2Periph_USART1, ENABLE);

    /* PA9：USART1_TX */
    gpio.GPIO_Pin = GPIO_Pin_9;
    gpio.GPIO_Mode = GPIO_Mode_AF_PP;
    gpio.GPIO_Speed = GPIO_Speed_50MHz;
    GPIO_Init(GPIOA, &gpio);

    /* PA10：USART1_RX */
    gpio.GPIO_Pin = GPIO_Pin_10;
    gpio.GPIO_Mode = GPIO_Mode_IN_FLOATING;
    GPIO_Init(GPIOA, &gpio);

    USART_StructInit(&usart);
    usart.USART_BaudRate = 9600;
    usart.USART_WordLength = USART_WordLength_8b;
    usart.USART_StopBits = USART_StopBits_1;
    usart.USART_Parity = USART_Parity_No;
    usart.USART_HardwareFlowControl = USART_HardwareFlowControl_None;
    usart.USART_Mode = USART_Mode_Tx | USART_Mode_Rx;

    USART_Init(USART1, &usart);
    USART_Cmd(USART1, ENABLE);
}

int main(void)
{
    GPIO_InitTypeDef gpio;

    uint8_t light_mode = 0;
    uint8_t light_power = 1;
    uint16_t brightness = 200;

    uint8_t screen_ready;
    uint8_t screen_dirty = 1;

    uint32_t dht_last_read;
    uint32_t screen_last_refresh;
    uint32_t pot_last_read;
    uint32_t now;

    /* 三个按键：PB0、PB1、PB10 */
    const uint16_t key_pins[3] = {
        GPIO_Pin_0, GPIO_Pin_1, GPIO_Pin_10
    };

    uint8_t key_raw[3] = {0};
    uint8_t key_stable[3] = {0};
    uint32_t key_change_time[3] = {0};

    uint32_t pb0_press_time = 0;
    uint8_t pb0_long_handled = 0;

    uint16_t pot_anchor = 0;
    uint16_t pot_value;
    uint8_t i;

    Bluetooth_USART1_Init();
    PWM_Init();
    Pot_Init();
    RTC_Init();
    DHT11_Init();
	Voice_USART2_Init();

    RCC_APB2PeriphClockCmd(RCC_APB2Periph_GPIOB, ENABLE);

    gpio.GPIO_Pin = GPIO_Pin_0 |
                    GPIO_Pin_1 |
                    GPIO_Pin_10;
    gpio.GPIO_Mode = GPIO_Mode_IPU;
    gpio.GPIO_Speed = GPIO_Speed_2MHz;
    GPIO_Init(GPIOB, &gpio);

    /* 上电后先读取上次保存的灯光状态 */
LampMemory_Load(&light_power, &light_mode, &brightness);

Light_Set(light_mode, light_power ? brightness : 0);

screen_ready = (Screen_Init() == 0);

    now = GetTick();
    dht_last_read = now;
    screen_last_refresh = now;
    pot_last_read = now;

    while (1)
    {
        now = GetTick();

        /* 按键消抖，按住时不阻塞其他功能 */
        for (i = 0; i < 3; i++)
        {
            uint8_t pressed;

            pressed =
                (GPIO_ReadInputDataBit(GPIOB, key_pins[i])
                 == Bit_RESET);

            if (pressed != key_raw[i])
            {
                key_raw[i] = pressed;
                key_change_time[i] = now;
            }

            if (key_raw[i] != key_stable[i] &&
                (uint32_t)(now - key_change_time[i]) >= 20U)
            {
                key_stable[i] = key_raw[i];

                if (key_stable[i])
                {
                    /* 按下 */
                    if (i == 0)
                    {
                        pb0_press_time = now;
                        pb0_long_handled = 0;
                    }
                    else if (i == 1)
                    {
                        brightness += 200;

                        if (brightness > 1000)
                        {
                            brightness = 200;
                        }

                        screen_dirty = 1;
                    }
                    else
                    {
                        light_power = !light_power;
                        screen_dirty = 1;
                    }
                }
                else if (i == 0 && !pb0_long_handled)
                {
                    /* PB0 短按，在松手时处理 */
                    if (time_edit_mode == 0)
                    {
                        light_mode = !light_mode;
                    }
                    else if (time_edit_mode == 1)
                    {
                        time_edit_mode = 2;
                        pot_anchor = Pot_Read();
                    }
                    else
                    {
                        uint8_t hour_bcd;
                        uint8_t minute_bcd;

                        hour_bcd =
                            (uint8_t)(((time_edit_hour / 10) << 4)
                                      | (time_edit_hour % 10));

                        minute_bcd =
                            (uint8_t)(((time_edit_minute / 10) << 4)
                                      | (time_edit_minute % 10));

                        RTC_WriteReg(0x8E, 0x00);

                        /* 暂停走时，再写入设置值 */
                        RTC_WriteReg(0x80, 0x80);
                        RTC_WriteReg(0x84, hour_bcd);
                        RTC_WriteReg(0x82, minute_bcd);

                        /* 从 00 秒开始走时 */
                        RTC_WriteReg(0x80, 0x00);
                        RTC_WriteReg(0x8E, 0x80);

                        time_edit_mode = 0;
                    }

                    screen_dirty = 1;
                }
            }
        }

        /* PB0 长按：只触发一次，松手不再触发短按 */
        if (key_stable[0] &&
            key_raw[0] &&
            !pb0_long_handled &&
            (uint32_t)(now - pb0_press_time) >= 1000U)
        {
            uint8_t second;

            pb0_long_handled = 1;

            if (time_edit_mode == 0)
            {
                if (!RTC_ReadTime(&time_edit_hour,
                                  &time_edit_minute,
                                  &second))
                {
                    time_edit_hour = 0;
                    time_edit_minute = 0;
                }

                pot_anchor = Pot_Read();
                time_edit_mode = 1;
                screen_dirty = 1;
            }
        }

        /* 只有进入校时模式，电位器才调整时间 */
        if (time_edit_mode != 0 &&
            (uint32_t)(now - pot_last_read) >= 50U)
        {
            pot_last_read = now;
            pot_value = Pot_Read();

            /* 移动超过32个ADC刻度才接受变化，减少抖动 */
            if ((int32_t)pot_value - (int32_t)pot_anchor >= 32 ||
                (int32_t)pot_anchor - (int32_t)pot_value >= 32)
            {
                pot_anchor = pot_value;

                if (time_edit_mode == 1)
                {
                    time_edit_hour =
                        (uint8_t)((uint32_t)pot_value * 24U / 4096U);
                }
                else
                {
                    time_edit_minute =
                        (uint8_t)((uint32_t)pot_value * 60U / 4096U);
                }

                screen_dirty = 1;
            }
        }

        /* 蓝牙单字符控制 */
        if (USART_GetFlagStatus(USART1, USART_FLAG_RXNE) == SET)
        {
            uint8_t received;
            uint8_t valid = 1;

            received = (uint8_t)USART_ReceiveData(USART1);

            switch (received)
            {
                case '0': light_power = 0; break;
                case '1': light_power = 1; break;
                case '2': light_mode = 0; break;
                case '3': light_mode = 1; break;
                case '4': brightness = 200; break;
                case '5': brightness = 400; break;
                case '6': brightness = 600; break;
                case '7': brightness = 800; break;
                case '8': brightness = 1000; break;
                default: valid = 0; break;
            }

            if (valid)
            {
                screen_dirty = 1;
            }
        }

        /* 每2秒采集温湿度 */
        if ((uint32_t)(now - dht_last_read) >= 2000U)
        {
            dht_ready = DHT11_Read(&room_temp, &room_humi);
            dht_last_read = GetTick();
            screen_dirty = 1;
        }
		
		/* 接收语音板的灯光控制命令 */
if (USART_GetFlagStatus(USART2, USART_FLAG_RXNE) == SET)
{
    uint8_t voice_data;
    uint8_t voice_valid = 1;

    voice_data = (uint8_t)USART_ReceiveData(USART2);

    switch (voice_data)
    {
        case '0': light_power = 0; break;
        case '1': light_power = 1; break;
        case '2': light_mode = 0; break;
        case '3': light_mode = 1; break;
        case '4': brightness = 200; break;
        case '5': brightness = 400; break;
        case '6': brightness = 600; break;
        case '7': brightness = 800; break;
        case '8': brightness = 1000; break;
        default: voice_valid = 0; break;
    }

    if (voice_valid)
    {
        Light_Set(light_mode, light_power ? brightness : 0);
        screen_dirty = 1;
    }
}

        Light_Set(light_mode, light_power ? brightness : 0);
		LampMemory_Task(light_power, light_mode, brightness);

        /* 状态变化时刷新，平时每200毫秒刷新一次 */
        now = GetTick();

        if (screen_ready &&
            (screen_dirty ||
             (uint32_t)(now - screen_last_refresh) >= 200U))
        {
            Lamp_Show(light_power, light_mode, brightness);

            screen_last_refresh = GetTick();
            screen_dirty = 0;
        }
    }
}


static void DHT11_Init(void)
{
    GPIO_InitTypeDef gpio;

    RCC_APB2PeriphClockCmd(RCC_APB2Periph_GPIOA, ENABLE);

    GPIO_SetBits(GPIOA, DHT_PIN);

    gpio.GPIO_Pin = DHT_PIN;
    gpio.GPIO_Mode = GPIO_Mode_Out_OD;
    gpio.GPIO_Speed = GPIO_Speed_2MHz;
    GPIO_Init(GPIOA, &gpio);

    Delay_Init();
}

static uint8_t DHT11_WaitEnd(BitAction level)
{
    uint16_t timeout = 120;

    while (DHT_READ() == level)
    {
        if (timeout == 0)
        {
            return 0;
        }

        timeout--;
        DelayUs(1);
    }

    return 1;
}

static uint8_t DHT11_Read(uint8_t *temp, uint8_t *humi)
{
    uint8_t data[5] = {0};
    uint8_t byte_index;
    uint8_t bit_index;

    GPIO_ResetBits(GPIOA, DHT_PIN);
    Delay(20);

    GPIO_SetBits(GPIOA, DHT_PIN);
    DelayUs(10);

    if (!DHT11_WaitEnd(Bit_SET))
    {
        return 2;
    }

    if (!DHT11_WaitEnd(Bit_RESET))
    {
        return 3;
    }

    if (!DHT11_WaitEnd(Bit_SET))
    {
        return 4;
    }

    for (byte_index = 0; byte_index < 5; byte_index++)
    {
        for (bit_index = 0; bit_index < 8; bit_index++)
        {
            if (!DHT11_WaitEnd(Bit_RESET))
            {
                return 5;
            }

            DelayUs(40);
            data[byte_index] <<= 1;

            if (DHT_READ() == Bit_SET)
            {
                data[byte_index] |= 1;

                if (!DHT11_WaitEnd(Bit_SET))
                {
                    return 6;
                }
            }
        }
    }

    if ((uint8_t)(data[0] + data[1] +
                  data[2] + data[3]) != data[4])
    {
        return 7;
    }

    if (data[0] > 100 || data[2] > 50)
    {
        return 8;
    }

    *humi = data[0];
    *temp = data[2];

    return 1;
}

/* PA4：ADC1 通道4 */
static void Pot_Init(void)
{
    GPIO_InitTypeDef gpio;
    ADC_InitTypeDef adc;

    RCC_APB2PeriphClockCmd(RCC_APB2Periph_GPIOA |
                           RCC_APB2Periph_ADC1, ENABLE);

    /* 常见 72MHz 系统下，ADC 时钟为 12MHz */
    RCC_ADCCLKConfig(RCC_PCLK2_Div6);

    gpio.GPIO_Pin = GPIO_Pin_4;
    gpio.GPIO_Mode = GPIO_Mode_AIN;
    gpio.GPIO_Speed = GPIO_Speed_2MHz;
    GPIO_Init(GPIOA, &gpio);

    ADC_StructInit(&adc);
    adc.ADC_Mode = ADC_Mode_Independent;
    adc.ADC_ScanConvMode = DISABLE;
    adc.ADC_ContinuousConvMode = DISABLE;
    adc.ADC_ExternalTrigConv = ADC_ExternalTrigConv_None;
    adc.ADC_DataAlign = ADC_DataAlign_Right;
    adc.ADC_NbrOfChannel = 1;
    ADC_Init(ADC1, &adc);

    ADC_RegularChannelConfig(ADC1, ADC_Channel_4, 1,
                             ADC_SampleTime_239Cycles5);

    ADC_Cmd(ADC1, ENABLE);
    Delay(1);

    ADC_ResetCalibration(ADC1);
    while (ADC_GetResetCalibrationStatus(ADC1) == SET)
    {
    }

    ADC_StartCalibration(ADC1);
    while (ADC_GetCalibrationStatus(ADC1) == SET)
    {
    }
}

static uint16_t Pot_Read(void)
{
    uint32_t sum = 0;
    uint8_t i;

    /* 连续采样16次，取平均值 */
    for (i = 0; i < 16; i++)
    {
        ADC_ClearFlag(ADC1, ADC_FLAG_EOC);
        ADC_SoftwareStartConvCmd(ADC1, ENABLE);

        while (ADC_GetFlagStatus(ADC1, ADC_FLAG_EOC) == RESET)
        {
        }

        sum += ADC_GetConversionValue(ADC1);
    }

    return (uint16_t)(sum / 16);
}

static void Lamp_Show(uint8_t power,
                      uint8_t mode,
                      uint16_t brightness)
{
    if (time_edit_mode == 0)
    {
        Screen_Update(power, mode, brightness);
        return;
    }

    OLED_Clear(&screen);

    OLED_StartTextRegion(&screen, 0, 0, 128, 16);
    OLED_DrawString(&screen,
                    time_edit_mode == 1 ? "SET HOUR"
                                        : "SET MINUTE");
    OLED_StopTextRegion(&screen);

    OLED_StartTextRegion(&screen, 0, 16, 128, 16);
    OLED_Printf(&screen, "%02u:%02u",
                (unsigned int)time_edit_hour,
                (unsigned int)time_edit_minute);
    OLED_StopTextRegion(&screen);

    OLED_StartTextRegion(&screen, 0, 32, 128, 16);
    OLED_DrawString(&screen, "TURN POT");
    OLED_StopTextRegion(&screen);

    OLED_StartTextRegion(&screen, 0, 48, 128, 16);
    OLED_DrawString(&screen,
                    time_edit_mode == 1 ? "PB0: NEXT"
                                        : "PB0: SAVE");
    OLED_StopTextRegion(&screen);

    OLED_SendBuffer(&screen);
}

#define MEM_BASE       0x0800F800UL
#define MEM_PAGE_SIZE  1024UL
#define MEM_MAGIC      0x4C50U
#define MEM_SLOTS      256U

static uint16_t mem_next_slot = 0;
static uint32_t mem_sequence = 0;
static uint16_t mem_saved = 0xFFFFU;
static uint16_t mem_pending = 0xFFFFU;
static uint32_t mem_changed_at = 0;

/* 每条记录8字节：
   序号4字节，状态2字节，有效标记2字节 */
static uint32_t LampMemory_Address(uint16_t slot)
{
    return MEM_BASE + (uint32_t)slot * 8U;
}

static uint16_t LampMemory_Pack(uint8_t power,
                                uint8_t mode,
                                uint16_t brightness)
{
    return (uint16_t)((brightness & 0x07FFU) |
                     ((uint16_t)(mode != 0) << 11) |
                     ((uint16_t)(power != 0) << 12));
}

static uint8_t LampMemory_Valid(uint16_t state)
{
    uint16_t brightness = state & 0x07FFU;

    return ((state & 0xE000U) == 0 &&
            brightness >= 200 &&
            brightness <= 1000 &&
            brightness % 200 == 0);
}

static void LampMemory_Load(uint8_t *power,
                             uint8_t *mode,
                             uint16_t *brightness)
{
    uint16_t slot;
    uint16_t latest_slot = 0;
    uint8_t found = 0;

    for (slot = 0; slot < MEM_SLOTS; slot++)
    {
        uint32_t address = LampMemory_Address(slot);
        uint16_t state = *(volatile uint16_t *)(address + 4U);
        uint16_t magic = *(volatile uint16_t *)(address + 6U);

        if (magic == MEM_MAGIC && LampMemory_Valid(state))
        {
            uint32_t sequence = *(volatile uint32_t *)address;

            if (!found ||
                (int32_t)(sequence - mem_sequence) > 0)
            {
                found = 1;
                latest_slot = slot;
                mem_sequence = sequence;
                mem_saved = state;
            }
        }
    }

    if (found)
    {
        *brightness = mem_saved & 0x07FFU;
        *mode = (uint8_t)((mem_saved >> 11) & 1U);
        *power = (uint8_t)((mem_saved >> 12) & 1U);

        mem_next_slot =
            (uint16_t)((latest_slot + 1U) % MEM_SLOTS);
    }

    mem_pending = LampMemory_Pack(*power, *mode, *brightness);
    mem_changed_at = GetTick();
}

static uint8_t LampMemory_Save(uint16_t state)
{
    uint32_t address = LampMemory_Address(mem_next_slot);
    uint32_t next_sequence = mem_sequence + 1U;
    FLASH_Status status = FLASH_COMPLETE;

    FLASH_Unlock();

    FLASH_ClearFlag(FLASH_FLAG_EOP |
                    FLASH_FLAG_PGERR |
                    FLASH_FLAG_WRPRTERR);

    /*
     * 到达一页开头时才擦除该页。
     * 最新有效记录此时位于另一页。
     */
    if ((address & (MEM_PAGE_SIZE - 1U)) == 0)
    {
        status = FLASH_ErasePage(address);
    }

    /*
     * 若上次写入中途断电，此槽位可能已被部分写入。
     * 跳过它，下次尝试后续槽位。
     */
    if (status == FLASH_COMPLETE &&
        (*(volatile uint32_t *)address != 0xFFFFFFFFUL ||
         *(volatile uint32_t *)(address + 4U) != 0xFFFFFFFFUL))
    {
        FLASH_Lock();

        mem_next_slot =
            (uint16_t)((mem_next_slot + 1U) % MEM_SLOTS);

        return 0;
    }

    if (status == FLASH_COMPLETE)
    {
        status = FLASH_ProgramHalfWord(
            address, (uint16_t)next_sequence);
    }

    if (status == FLASH_COMPLETE)
    {
        status = FLASH_ProgramHalfWord(
            address + 2U, (uint16_t)(next_sequence >> 16));
    }

    if (status == FLASH_COMPLETE)
    {
        status = FLASH_ProgramHalfWord(address + 4U, state);
    }

    /* 最后写有效标记，未写完的记录不会被加载 */
    if (status == FLASH_COMPLETE)
    {
        status = FLASH_ProgramHalfWord(address + 6U, MEM_MAGIC);
    }

    FLASH_Lock();

    if (status != FLASH_COMPLETE)
    {
        return 0;
    }

    mem_sequence = next_sequence;
    mem_saved = state;

    mem_next_slot =
        (uint16_t)((mem_next_slot + 1U) % MEM_SLOTS);

    return 1;
}

static void LampMemory_Task(uint8_t power,
                             uint8_t mode,
                             uint16_t brightness)
{
    uint16_t state = LampMemory_Pack(power, mode, brightness);
    uint32_t now = GetTick();

    if (state != mem_pending)
    {
        mem_pending = state;
        mem_changed_at = now;
    }

    if (state != mem_saved &&
        (uint32_t)(now - mem_changed_at) >= 3000U)
    {
        LampMemory_Save(state);
        mem_changed_at = GetTick();
    }
}

static void Voice_USART2_Init(void)
{
    GPIO_InitTypeDef gpio;
    USART_InitTypeDef usart;

    RCC_APB2PeriphClockCmd(RCC_APB2Periph_GPIOA, ENABLE);
    RCC_APB1PeriphClockCmd(RCC_APB1Periph_USART2, ENABLE);

    /* PA3：接收语音板发送的数据 */
    gpio.GPIO_Pin = GPIO_Pin_3;
    gpio.GPIO_Mode = GPIO_Mode_IPU;
    gpio.GPIO_Speed = GPIO_Speed_2MHz;
    GPIO_Init(GPIOA, &gpio);

    USART_StructInit(&usart);
    usart.USART_BaudRate = 9600;
    usart.USART_WordLength = USART_WordLength_8b;
    usart.USART_StopBits = USART_StopBits_1;
    usart.USART_Parity = USART_Parity_No;
    usart.USART_HardwareFlowControl =
        USART_HardwareFlowControl_None;
    usart.USART_Mode = USART_Mode_Rx;

    USART_Init(USART2, &usart);
    USART_Cmd(USART2, ENABLE);
}