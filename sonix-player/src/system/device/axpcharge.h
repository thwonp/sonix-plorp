#ifndef AXPCHARGE_H
#define AXPCHARGE_H

#include <stdbool.h>
#include <stdint.h>

// Charging: the R1's AXP2101 PMIC is also its charger, and there is no
// percentage limit, only two switches, both written to the PMIC over I2C
// (bus 0, address 0x34):
//
//   * the charge limit: target voltage 4.20 V instead of the stock 4.40 V
//     (REG64h). The charge tapers off and ends on its own at the lower
//     ceiling, around 80%; the charger itself is never switched off.
//   * the current limit: charge current at most 500 mA (REG62h). Never raises
//     a current that is already lower.
//
// Switching either off writes back what was there before. Both are asserted
// again every few seconds from the power tick.

// Applies both switches at once.
void axpcharge_set(bool limit_voltage, bool limit_current);

// Re-asserts the switches, at most every few seconds. Called from the power
// tick.
void axpcharge_tick(void);

// True while the voltage cap is on and the PMIC reports the charge as done:
// the cable is in and nothing more goes into the battery. As of the last tick.
bool axpcharge_holding(void);

// One register of the PMIC, read or written over the same bus. False when it
// does not answer, and always on the host.
bool axpcharge_reg_read(uint8_t reg, uint8_t *value);
bool axpcharge_reg_write(uint8_t reg, uint8_t value);

#endif /* AXPCHARGE_H */
