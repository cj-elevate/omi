#ifndef BUTTON_H
#define BUTTON_H

#include <zephyr/input/input.h>
#include <zephyr/kernel.h>

typedef enum { IDLE, GRACE } FSM_STATE_T;

int button_init();
void activate_button_work();
void register_button_service();
#include <stdbool.h>

#include "power_policy.h"

/* Power-off requests: post and return. The shutdown runs on its own thread (button.c). */
void turnoff_all(void);      /* deliberate: control characteristic opcode 0x02 */
void turnoff_critical(void); /* flat cell: skips the courtesy delays, cause battery_critical */

/* True once a shutdown has started; main() stops feeding the watchdog so a hung shutdown reboots. */
bool power_shutdown_in_progress(void);

/* Set before button_init(): the boot class (a System OFF wake arms the post-wake button filter). */
void button_set_boot_class(enum power_boot_class boot);
FSM_STATE_T get_current_button_state();

void force_button_state(FSM_STATE_T state);

// Input message queue from evt/button.c
extern struct k_msgq input_button;

#endif
