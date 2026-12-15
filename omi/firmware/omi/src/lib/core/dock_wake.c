#include "dock_wake.h"

#include <errno.h>
#include <nrfx.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/poweroff.h>

#include "power_policy.h"

LOG_MODULE_REGISTER(dock_wake, CONFIG_LOG_DEFAULT_LEVEL);

static const struct gpio_dt_spec usr_btn = GPIO_DT_SPEC_GET(DT_NODELABEL(usr_btn), gpios);
static const struct gpio_dt_spec vin_pin = GPIO_DT_SPEC_GET_OR(DT_NODELABEL(vin_detect_pin), gpios, {0});

/* power_policy_button_wake() assumes an active-low button (a press is a physical low), and the SENSE and
 * LATCH registers below are the P0 (button) and P1 (VIN) ports. GPIO_INT_LEVEL_LOW / _HIGH are physical
 * levels in Zephyr (GPIO_INT_LEVEL_ACTIVE / _INACTIVE are the logical ones). */
BUILD_ASSERT(DT_GPIO_FLAGS(DT_NODELABEL(usr_btn), gpios) & GPIO_ACTIVE_LOW, "usr_btn must be active low");
BUILD_ASSERT(DT_SAME_NODE(DT_GPIO_CTLR(DT_NODELABEL(usr_btn), gpios), DT_NODELABEL(gpio0)),
             "usr_btn must be on P0 (NRF_P0 below)");
#if DT_NODE_HAS_STATUS(DT_NODELABEL(vin_detect_pin), okay)
BUILD_ASSERT(DT_SAME_NODE(DT_GPIO_CTLR(DT_NODELABEL(vin_detect_pin), gpios), DT_NODELABEL(gpio1)),
             "vin_detect_pin must be on P1 (NRF_P1 below)");
#endif

static bool vin_configured;

static bool vin_node_ready(void)
{
    return vin_pin.port != NULL && device_is_ready(vin_pin.port);
}

int dock_wake_vin_read(void)
{
    if (!vin_node_ready()) {
        return -ENODEV;
    }
    if (!vin_configured) {
        int rc = gpio_pin_configure_dt(&vin_pin, GPIO_INPUT);

        if (rc < 0) {
            return rc;
        }
        vin_configured = true;
    }
    /* GPIO_ACTIVE_HIGH in the node: the logical level is the physical level. */
    return gpio_pin_get_dt(&vin_pin);
}

static uint32_t sense_field(NRF_GPIO_Type *port, uint8_t pin)
{
    return (port->PIN_CNF[pin] & GPIO_PIN_CNF_SENSE_Msk) >> GPIO_PIN_CNF_SENSE_Pos;
}

static int arm_level(const struct gpio_dt_spec *spec, enum power_wake_level level)
{
    return gpio_pin_interrupt_configure_dt(spec, level == POWER_WAKE_HIGH ? GPIO_INT_LEVEL_HIGH : GPIO_INT_LEVEL_LOW);
}

int dock_wake_enter_system_off(void)
{
    /* Interrupts still on: both pins become plain inputs (the dt flags keep the button pull-up). */
    int rc = gpio_pin_configure_dt(&usr_btn, GPIO_INPUT);

    if (rc < 0) {
        LOG_ERR("Could not configure usr_btn (%d)", rc);
        return rc;
    }
    bool vin_usable = vin_node_ready() && gpio_pin_configure_dt(&vin_pin, GPIO_INPUT) == 0;

    unsigned int key = irq_lock();

    /* 1. SENSE off on both pins, then clear their latches (write 1 clears), so no stale latch can wake
     *    System OFF at entry and no level interrupt can fire while the pins are re-armed. */
    (void)gpio_pin_interrupt_configure_dt(&usr_btn, GPIO_INT_DISABLE);
    NRF_P0->LATCH = BIT(usr_btn.pin);
    if (vin_usable) {
        (void)gpio_pin_interrupt_configure_dt(&vin_pin, GPIO_INT_DISABLE);
        NRF_P1->LATCH = BIT(vin_pin.pin);
    }

    /* 2. Sample both levels now that nothing can change the arming under us. */
    int button_pressed = gpio_pin_get_dt(&usr_btn);
    int vin_level = vin_usable ? gpio_pin_get_dt(&vin_pin) : -ENODEV;

    if (button_pressed < 0) {
        irq_unlock(key);
        LOG_ERR("Could not read usr_btn (%d)", button_pressed);
        return button_pressed;
    }

    /* 3. The button wake is mandatory: armed AND read back from the hardware, or no System OFF. A held
     *    button arms HIGH (wake on release), never the level it already has. */
    enum power_wake_level button_want = power_policy_button_wake(button_pressed > 0);
    bool button_armed = arm_level(&usr_btn, button_want) == 0;
    bool button_sense_ok = button_armed && power_policy_sense_matches(button_want, sense_field(NRF_P0, usr_btn.pin));

    if (power_policy_arm_verdict(button_armed, button_sense_ok) != POWER_OFF_ENTER_SYSTEM_OFF) {
        (void)gpio_pin_interrupt_configure_dt(&usr_btn, GPIO_INT_DISABLE);
        irq_unlock(key);
        LOG_ERR("usr_btn wake not verified (armed %d, sense ok %d)", button_armed, button_sense_ok);
        return -EIO;
    }

    /* 4. The charger input is a second source (also when the button is held: a stuck button must not
     *    leave the pendant with no way to wake). A failure drops it; it never blocks the button wake. */
    enum power_wake_level vin_want = power_policy_vin_wake(vin_level >= 0, vin_level > 0);

    if (vin_want != POWER_WAKE_NONE &&
        (arm_level(&vin_pin, vin_want) != 0 ||
         !power_policy_sense_matches(vin_want, sense_field(NRF_P1, vin_pin.pin)))) {
        (void)gpio_pin_interrupt_configure_dt(&vin_pin, GPIO_INT_DISABLE);
    }

    /* 5. Sleep with interrupts masked; a wake from System OFF is a reset. */
    sys_poweroff();

    /* Unreachable: sys_poweroff() does not return. If it ever does, no wake source is lost: reboot. */
    irq_unlock(key);
    return -EIO;
}
