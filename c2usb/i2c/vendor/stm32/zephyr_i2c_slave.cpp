// SPDX-License-Identifier: MPL-2.0
#include "i2c/vendor/stm32/zephyr_i2c_slave.hpp"
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <new>
#include <optional>
#include <span>
#include "i2c/slave.hpp"
#include "i2c/vendor/stm32/hal_i2c_slave.hpp"
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/stm32_clock_control.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/dt-bindings/i2c/i2c.h>
#include <zephyr/irq.h>
#include <zephyr/logging/log.h>
extern "C"
{
#include <zephyr/drivers/dma/dma_stm32.h>
}
#include <stm32_ll_dma.h>

LOG_MODULE_REGISTER(c2usb_i2c_stm32, CONFIG_C2USB_I2C_STM32_LOG_LEVEL);

// the SoC's I2C IP version determines the applicable compatible
#if C2USB_STM32_I2C_V2
#define DT_DRV_COMPAT c2usb_stm32_i2c_v2_target
static_assert(!DT_HAS_COMPAT_STATUS_OKAY(c2usb_stm32_i2c_v1_target),
              "The SoC has I2C v2 IP, use the c2usb,stm32-i2c-v2-target compatible");
#else
#define DT_DRV_COMPAT c2usb_stm32_i2c_v1_target
static_assert(!DT_HAS_COMPAT_STATUS_OKAY(c2usb_stm32_i2c_v2_target),
              "The SoC has I2C v1 IP, use the c2usb,stm32-i2c-v1-target compatible");
#endif

// the DMA buffers are provided by the application / c2usb classes without cache maintenance
static_assert(!IS_ENABLED(CONFIG_DCACHE),
              "c2usb STM32 I2C target driver doesn't support data cache maintenance");
// the DMAMUX channel to DMA controller mapping is only implemented for channel based DMA (v2)
static_assert(!(IS_ENABLED(CONFIG_DMAMUX_STM32) and IS_ENABLED(CONFIG_DMA_STM32_V1)),
              "c2usb STM32 I2C target driver doesn't support DMAMUX with stream based DMA");

namespace i2c::stm32::zephyr
{
namespace
{
/// @brief  The DMA controller channel that serves a devicetree DMA channel
struct dma_route
{
    uintptr_t base;        ///< DMA controller registers
    uint32_t index;        ///< 0-based channel index of the controller
    uint32_t irq_priority; ///< priority of the channel's interrupt
};

struct dma_channel
{
    const ::device* dev; ///< DMA controller or DMAMUX device
    uint32_t channel;    ///< channel number of dev, as in the devicetree
    uint32_t slot;       ///< DMA request
    uint32_t channel_config;
    dma_route route;
};

/// @brief  v2 IP timing preset from the devicetree
struct timing_preset
{
    uint32_t periph_clock;
    uint32_t bitrate;
    uint32_t timing;
};

struct config
{
    uintptr_t base;
    const stm32_pclken* pclken;
    size_t pclk_len;
    const pinctrl_dev_config* pcfg;
    gpio_dt_spec int_gpio;
    uint32_t bitrate;
    std::span<const timing_preset> timings;
    dma_channel tx_dma;
    dma_channel rx_dma;
    void (*irq_config)();
};

/// @brief  Zephyr integration of the STM32 HAL I2C slave driver.
class i2c_slave final : public hal_i2c_slave
{
  public:
    static int init(const ::device* dev);

    i2c_slave(I2C_HandleTypeDef& hi2c, const config& cfg);

  private:
    void set_pin_interrupt(bool asserted) override;

    const config& config_;
};

/// @brief  The Zephyr device data: the HAL handles must outlive the slave operating them.
struct device_data
{
    hal_handles handles;
    i2c_slave slave;

    device_data(const config& cfg, uint32_t timing)
        // NOLINTNEXTLINE(*-int-to-ptr, *-reinterpret-cast)
        : handles(reinterpret_cast<I2C_TypeDef*>(cfg.base), timing), slave(handles.i2c, cfg)
    {}
};

/// @brief  The Zephyr device API pointer of this driver,
///         only used to identify the devices of this driver.
constexpr int DEVICE_API_MARKER = 0;

/// @brief  Selects the HAL timing parameter for the current peripheral clock rate.
std::optional<uint32_t> get_timing(const config& cfg, uint32_t clock)
{
    if constexpr (C2USB_STM32_I2C_V2)
    {
        // the TIMINGR value is computed for a specific clock rate and bitrate
        auto it = std::ranges::find_if(
            cfg.timings, [&](const timing_preset& preset)
            { return (preset.periph_clock == clock) and (preset.bitrate == cfg.bitrate); });
        return (it != cfg.timings.end()) ? std::optional(it->timing) : std::nullopt;
    }
    else
    {
        // the HAL derives the configuration from the bitrate and the APB1 clock rate
        return cfg.bitrate;
    }
}

/// @brief  The HAL DMA configuration is fixed for I2C transfers,
///         of the devicetree channel configuration only the priority is used.
/// @param  channel_config: the devicetree channel configuration
/// @param  direction: the expected direction of the channel
/// @return true if the devicetree configuration matches the HAL configuration
consteval bool is_valid_channel_config(uint32_t channel_config, dma_channel_direction direction)
{
    return (STM32_DMA_CONFIG_DIRECTION(channel_config) == direction) and
           (STM32_DMA_CONFIG_CYCLIC(channel_config) == 0) and
           (STM32_DMA_CONFIG_PERIPHERAL_ADDR_INC(channel_config) == 0) and
           (STM32_DMA_CONFIG_MEMORY_ADDR_INC(channel_config) == 1) and
           (STM32_DMA_CONFIG_PERIPHERAL_DATA_SIZE(channel_config) == 1) and
           (STM32_DMA_CONFIG_MEMORY_DATA_SIZE(channel_config) == 1);
}

void dma_callback([[maybe_unused]] const ::device* dev, void* user_data,
                  [[maybe_unused]] uint32_t channel, [[maybe_unused]] int status)
{
    // the HAL handles the DMA flags and status on its own
    HAL_DMA_IRQHandler(static_cast<DMA_HandleTypeDef*>(user_data));
}

/// @brief  Reserves the DMA channel in the Zephyr DMA driver, which routes the channel's
///         interrupt to the HAL DMA driver, and configures the HAL DMA handle.
/// @param  ch: the devicetree DMA channel
/// @param  hdma: the HAL DMA handle
/// @param  direction: DMA_MEMORY_TO_PERIPH or DMA_PERIPH_TO_MEMORY
int setup_dma(const dma_channel& ch, DMA_HandleTypeDef& hdma, uint32_t direction)
{
    if (!device_is_ready(ch.dev))
    {
        LOG_ERR("DMA device %s not ready", ch.dev->name);
        return -ENODEV;
    }

    // the channel is managed by the HAL, the Zephyr DMA driver only dispatches its interrupt
    // (the DMAMUX driver also programs the request of the mux channel)
    struct dma_config cfg{
        .dma_slot = ch.slot,
        .linked_channel = STM32_DMA_HAL_OVERRIDE,
        .user_data = &hdma,
        .dma_callback = dma_callback,
    };
    if (int ret = dma_config(ch.dev, ch.channel, &cfg); ret != 0)
    {
        LOG_ERR("DMA channel %u config failed: %d", ch.channel, ret);
        return ret;
    }

    constexpr std::array<uint32_t, 4> priorities{
        DMA_PRIORITY_LOW,
        DMA_PRIORITY_MEDIUM,
        DMA_PRIORITY_HIGH,
        DMA_PRIORITY_VERY_HIGH,
    };
#ifdef CONFIG_DMA_STM32_V1
    // NOLINTNEXTLINE(*-int-to-ptr, *-reinterpret-cast)
    auto* dma_base = reinterpret_cast<DMA_TypeDef*>(ch.route.base);
    // NOLINTNEXTLINE(*-int-to-ptr): the Zephyr macro casts the stream's register address
    hdma.Instance = STM32_DMA_GET_INSTANCE(dma_base, ch.route.index + STM32_DMA_STREAM_OFFSET);
#else
    // STM32_DMA_GET_INSTANCE() passes a 0 based index to the LL, but the LL channel IDs are
    // 1 based on some series (e.g. F0, F1, F3, C0), selecting the wrong channel there:
    // locate the channel registers directly, their layout is the same in all DMA instances
    constexpr uintptr_t first_channel_offset = DMA1_Channel1_BASE - DMA1_BASE;
    constexpr uintptr_t channel_stride = DMA1_Channel2_BASE - DMA1_Channel1_BASE;
    // NOLINTNEXTLINE(*-int-to-ptr, *-reinterpret-cast)
    hdma.Instance = reinterpret_cast<DMA_Channel_TypeDef*>(
        ch.route.base + first_channel_offset + (channel_stride * ch.route.index));
#endif
    hdma.Init = {};
    hdma.Init.Direction = direction;
    hdma.Init.PeriphInc = DMA_PINC_DISABLE;
    hdma.Init.MemInc = DMA_MINC_ENABLE;
    hdma.Init.PeriphDataAlignment = DMA_PDATAALIGN_BYTE;
    hdma.Init.MemDataAlignment = DMA_MDATAALIGN_BYTE;
    hdma.Init.Mode = DMA_NORMAL;
    hdma.Init.Priority = priorities[STM32_DMA_CONFIG_PRIORITY(ch.channel_config)];
#ifdef CONFIG_DMA_STM32_V1
    // streams with channel selection
    hdma.Init.Channel = ch.slot * DMA_CHANNEL_1;
    hdma.Init.FIFOMode = DMA_FIFOMODE_DISABLE;
#elif !DT_HAS_COMPAT_STATUS_OKAY(st_stm32_dma_v2bis)
    // channels with request selection, either in the DMA or in the DMAMUX
    // (v2bis has fixed request mapping)
    hdma.Init.Request = ch.slot;
#endif
    return 0;
}

device_data& data_from_ptr(const void* ptr)
{
    // the device data, passed as const void* to the ISRs, which operate on it
    // NOLINTNEXTLINE(*-const-cast)
    return *std::launder(static_cast<device_data*>(const_cast<void*>(ptr)));
}

void ev_isr(const void* arg)
{
    data_from_ptr(arg).slave.ev_irq_handler();
}

[[maybe_unused]] void er_isr(const void* arg)
{
    data_from_ptr(arg).slave.er_irq_handler();
}
} // namespace

i2c_slave::i2c_slave(I2C_HandleTypeDef& hi2c, const config& cfg)
    : hal_i2c_slave(hi2c), config_(cfg)
{}

i2c::slave* get_slave(const ::device* dev)
{
    if ((dev == nullptr) or (dev->api != &DEVICE_API_MARKER) or !device_is_ready(dev))
    {
        return nullptr;
    }
    return &data_from_ptr(dev->data).slave;
}

void i2c_slave::set_pin_interrupt(bool asserted)
{
    // the pin's active level is configured in the devicetree
    gpio_pin_set_dt(&config_.int_gpio, asserted ? 1 : 0);
}

int i2c_slave::init(const ::device* dev)
{
    const auto& cfg = *static_cast<const config*>(dev->config);
    const auto* clk = DEVICE_DT_GET(STM32_CLOCK_CONTROL_NODE);
    // NOLINTBEGIN(*-const-cast)
    auto* bus_clk = const_cast<stm32_pclken*>(&cfg.pclken[0]);
    auto* kernel_clk = const_cast<stm32_pclken*>(&cfg.pclken[cfg.pclk_len - 1]);
    // NOLINTEND(*-const-cast)

    if (!gpio_is_ready_dt(&cfg.int_gpio))
    {
        LOG_ERR("INT GPIO not ready");
        return -ENODEV;
    }
    int ret = gpio_pin_configure_dt(&cfg.int_gpio, GPIO_OUTPUT_INACTIVE);
    if (ret != 0)
    {
        return ret;
    }

    ret = pinctrl_apply_state(cfg.pcfg, PINCTRL_STATE_DEFAULT);
    if (ret != 0)
    {
        LOG_ERR("I2C pinctrl setup failed: %d", ret);
        return ret;
    }

    if (!device_is_ready(clk))
    {
        return -ENODEV;
    }
    ret = clock_control_on(clk, bus_clk);
    if ((ret == 0) and (cfg.pclk_len > 1))
    {
        ret = clock_control_configure(clk, kernel_clk, nullptr);
    }
    uint32_t clock_rate{};
    if (ret == 0)
    {
        ret = clock_control_get_rate(clk, kernel_clk, &clock_rate);
    }
    if (ret != 0)
    {
        LOG_ERR("I2C clock setup failed: %d", ret);
        return ret;
    }

    auto timing = get_timing(cfg, clock_rate);
    if (!timing.has_value())
    {
        LOG_ERR("No I2C timings entry for %u Hz bitrate at %u Hz clock", cfg.bitrate, clock_rate);
        return -EINVAL;
    }

    auto& handles = (new (dev->data) device_data(cfg, timing.value()))->handles;

    ret = setup_dma(cfg.tx_dma, handles.dma_tx, DMA_MEMORY_TO_PERIPH);
    if (ret == 0)
    {
        ret = setup_dma(cfg.rx_dma, handles.dma_rx, DMA_PERIPH_TO_MEMORY);
    }
    if (ret != 0)
    {
        return ret;
    }
    if (!handles.init_dma())
    {
        LOG_ERR("HAL DMA init failed");
        return -EIO;
    }

    cfg.irq_config();
    return 0;
}
} // namespace i2c::stm32::zephyr

using i2c::stm32::zephyr::device_data;
using i2c::stm32::zephyr::i2c_slave;
// IRQ_CONNECT requires unqualified ISR names
// NOLINTNEXTLINE(misc-unused-using-decls): only used with a separate error interrupt
using i2c::stm32::zephyr::er_isr;
using i2c::stm32::zephyr::ev_isr;

#define C2USB_DMA_IRQ_PRIO_BY_IDX(idx, node_id) DT_IRQ_BY_IDX(node_id, idx, priority)

// the DMA controller has one interrupt entry per channel / stream
#define C2USB_DMA_IRQ_PRIOS(node_id)                                                               \
    std::array<uint32_t, DT_NUM_IRQS(node_id)>                                                     \
    {                                                                                              \
        LISTIFY(DT_NUM_IRQS(node_id), C2USB_DMA_IRQ_PRIO_BY_IDX, (, ), node_id)                    \
    }

#define C2USB_DMA_ROUTE(node_id, index)                                                            \
    (i2c::stm32::zephyr::dma_route{DT_REG_ADDR(node_id), (index),                                  \
                                   C2USB_DMA_IRQ_PRIOS(node_id)[index]})

// DMAMUX channels are assigned to the DMA controller channels in order, see dmamux_stm32.c
#define C2USB_DMAMUX_ROUTE_BY_CTLR(node_id, mux_channel)                                           \
    C2USB_DMA_ROUTE(node_id, (mux_channel) - DT_PROP_OR(node_id, dma_offset, 0))

#define C2USB_DMAMUX_CTLR_END(node_id)                                                             \
    (DT_PROP_OR(node_id, dma_offset, 0) + DT_PROP_OR(node_id, dma_requests, 0))

// an out of range channel fails the constant evaluation with an out of bounds IRQ index
#define C2USB_DMAMUX_ROUTE(mux_channel)                                                            \
    COND_CODE_1(DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(dma2)),                                       \
                ((((mux_channel) < C2USB_DMAMUX_CTLR_END(DT_NODELABEL(dma1)))                      \
                      ? C2USB_DMAMUX_ROUTE_BY_CTLR(DT_NODELABEL(dma1), mux_channel)                \
                      : C2USB_DMAMUX_ROUTE_BY_CTLR(DT_NODELABEL(dma2), mux_channel))),             \
                (C2USB_DMAMUX_ROUTE_BY_CTLR(DT_NODELABEL(dma1), mux_channel)))

#define C2USB_I2C_STM32_DMA_ROUTE(inst, name)                                                      \
    COND_CODE_1(DT_NODE_HAS_COMPAT(DT_INST_DMAS_CTLR_BY_NAME(inst, name), st_stm32_dmamux),        \
                (C2USB_DMAMUX_ROUTE(DT_INST_DMAS_CELL_BY_NAME(inst, name, channel))),              \
                (C2USB_DMA_ROUTE(DT_INST_DMAS_CTLR_BY_NAME(inst, name),                            \
                                 DT_INST_DMAS_CELL_BY_NAME(inst, name, channel) -                  \
                                     STM32_DMA_STREAM_OFFSET)))

#define C2USB_I2C_STM32_EV_IRQ_NAME(inst)                                                          \
    COND_CODE_1(DT_INST_IRQ_HAS_NAME(inst, combined), (combined), (event))

// the HAL I2C state machine is driven by both the I2C and the DMA interrupts,
// they must not preempt each other
#define C2USB_I2C_STM32_IRQ_PRIO_CHECK(inst, irq_name)                                             \
    static_assert((DT_INST_IRQ_BY_NAME(inst, irq_name, priority) ==                                \
                   c2usb_i2c_stm32_tx_route_##inst.irq_priority) and                               \
                      (DT_INST_IRQ_BY_NAME(inst, irq_name, priority) ==                            \
                       c2usb_i2c_stm32_rx_route_##inst.irq_priority),                              \
                  "I2C and DMA IRQ priorities must be identical");

#define C2USB_I2C_STM32_IRQ_CONNECT(inst, irq_name, isr)                                           \
    IRQ_CONNECT(DT_INST_IRQ_BY_NAME(inst, irq_name, irq),                                          \
                DT_INST_IRQ_BY_NAME(inst, irq_name, priority), isr, &c2usb_i2c_stm32_data_##inst,  \
                0);                                                                                \
    irq_enable(DT_INST_IRQ_BY_NAME(inst, irq_name, irq));

#define C2USB_I2C_STM32_DMA_CHECK(inst, name, direction)                                           \
    static_assert(i2c::stm32::zephyr::is_valid_channel_config(                                     \
                      STM32_DT_INST_DMA_CHANNEL_CONFIG(inst, name), direction),                    \
                  "DMA " #name " channel-config must be STM32_DMA_PERIPH_TX/RX (8-bit data),"      \
                  " only a priority may be added");

#define C2USB_I2C_STM32_DMA_CHANNEL(inst, name)                                                    \
    {                                                                                              \
        .dev = DEVICE_DT_GET(DT_INST_DMAS_CTLR_BY_NAME(inst, name)),                               \
        .channel = DT_INST_DMAS_CELL_BY_NAME(inst, name, channel),                                 \
        .slot = STM32_DT_INST_DMA_SLOT(inst, name),                                                \
        .channel_config = STM32_DT_INST_DMA_CHANNEL_CONFIG(inst, name),                            \
        .route = c2usb_i2c_stm32_##name##_route_##inst,                                            \
    }

#define C2USB_I2C_STM32_INT_GPIO(child) GPIO_DT_SPEC_GET(child, int_gpios)

#define C2USB_I2C_STM32_TIMINGS_DEFINE(inst)                                                       \
    COND_CODE_1(                                                                                   \
        DT_INST_NODE_HAS_PROP(inst, timings),                                                      \
        (static_assert((DT_INST_PROP_LEN(inst, timings) % 3) == 0,                                 \
                       "timings must be triplets of <periph_clock bitrate timing>");               \
         static constexpr i2c::stm32::zephyr::timing_preset c2usb_i2c_stm32_timings_##inst[] =     \
             DT_INST_PROP(inst, timings);),                                                        \
        ())

#define C2USB_I2C_STM32_TIMINGS(inst)                                                              \
    COND_CODE_1(DT_INST_NODE_HAS_PROP(inst, timings), (std::span(c2usb_i2c_stm32_timings_##inst)), \
                ({}))

#define C2USB_I2C_STM32_DEFINE(inst)                                                               \
    static_assert(DT_CHILD_NUM_STATUS_OKAY(DT_DRV_INST(inst)) == 1,                                \
                  "Exactly one I2C target function (child node) is supported");                    \
    C2USB_I2C_STM32_DMA_CHECK(inst, tx, MEMORY_TO_PERIPHERAL)                                      \
    C2USB_I2C_STM32_DMA_CHECK(inst, rx, PERIPHERAL_TO_MEMORY)                                      \
    static constexpr auto c2usb_i2c_stm32_tx_route_##inst = C2USB_I2C_STM32_DMA_ROUTE(inst, tx);   \
    static constexpr auto c2usb_i2c_stm32_rx_route_##inst = C2USB_I2C_STM32_DMA_ROUTE(inst, rx);   \
    C2USB_I2C_STM32_IRQ_PRIO_CHECK(inst, C2USB_I2C_STM32_EV_IRQ_NAME(inst))                        \
    IF_DISABLED(DT_INST_IRQ_HAS_NAME(inst, combined),                                              \
                (C2USB_I2C_STM32_IRQ_PRIO_CHECK(inst, error)))                                     \
    PINCTRL_DT_INST_DEFINE(inst);                                                                  \
    static const stm32_pclken c2usb_i2c_stm32_pclken_##inst[] = STM32_DT_INST_CLOCKS(inst);        \
    C2USB_I2C_STM32_TIMINGS_DEFINE(inst)                                                           \
    alignas(device_data) static uint8_t c2usb_i2c_stm32_data_##inst[sizeof(device_data)];          \
    static void c2usb_i2c_stm32_irq_config_##inst()                                                \
    {                                                                                              \
        C2USB_I2C_STM32_IRQ_CONNECT(inst, C2USB_I2C_STM32_EV_IRQ_NAME(inst), ev_isr)               \
        IF_DISABLED(DT_INST_IRQ_HAS_NAME(inst, combined),                                          \
                    (C2USB_I2C_STM32_IRQ_CONNECT(inst, error, er_isr)))                            \
    }                                                                                              \
    static const i2c::stm32::zephyr::config c2usb_i2c_stm32_config_##inst = {                      \
        .base = DT_INST_REG_ADDR(inst),                                                            \
        .pclken = c2usb_i2c_stm32_pclken_##inst,                                                   \
        .pclk_len = DT_INST_NUM_CLOCKS(inst),                                                      \
        .pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(inst),                                              \
        .int_gpio = DT_INST_FOREACH_CHILD_STATUS_OKAY(inst, C2USB_I2C_STM32_INT_GPIO),             \
        .bitrate = DT_INST_PROP_OR(inst, clock_frequency, I2C_BITRATE_STANDARD),                   \
        .timings = C2USB_I2C_STM32_TIMINGS(inst),                                                  \
        .tx_dma = C2USB_I2C_STM32_DMA_CHANNEL(inst, tx),                                           \
        .rx_dma = C2USB_I2C_STM32_DMA_CHANNEL(inst, rx),                                           \
        .irq_config = c2usb_i2c_stm32_irq_config_##inst,                                           \
    };                                                                                             \
    DEVICE_DT_INST_DEFINE(inst, i2c_slave::init, nullptr, c2usb_i2c_stm32_data_##inst,             \
                          &c2usb_i2c_stm32_config_##inst, POST_KERNEL,                             \
                          CONFIG_C2USB_I2C_STM32_INIT_PRIORITY,                                    \
                          &i2c::stm32::zephyr::DEVICE_API_MARKER);

// the timings property is a flat list of <periph_clock bitrate timing> triplets,
// that initializes the timing_preset array without braces around each preset
// NOLINTNEXTLINE(clang-diagnostic-missing-braces)
DT_INST_FOREACH_STATUS_OKAY(C2USB_I2C_STM32_DEFINE)
