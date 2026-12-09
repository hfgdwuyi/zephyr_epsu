/*!
 * @file fan_ctrl.h
 * @brief Fan control (requirement item 13)
 *
 * Behaviour (2026.12.09 requirement sheet):
 *   - after PDM init: both fans run at full speed for 3~5 s as a self test
 *   - afterwards the fans are driven by the two NTC temperatures, independent
 *     of the system on/off state:
 *       any temp  >= 40.0 C  -> both fans run at 50 % duty
 *       both temps <= 35.0 C -> both fans stop
 *   - the two temperatures are reported to the PC over Ethernet (not wired up
 *     yet; the values are exposed via fanCtrlGetTemp*() for the telemetry)
 */
/*----------------------------------------------------------------------------*/
#ifndef FAN_CTRL_H
#define FAN_CTRL_H

#include <stdbool.h>
#include <stdint.h>

/*! Start the power-on self test (both fans full speed) */
void fanCtrlInit(void);

/*! Periodic update, called every base tick */
void fanCtrlUpdate(void);

/*! Last temperatures read (x10, i.e. 400 = 40.0 C), INT16_MIN on sensor fault */
int16_t fanCtrlGetTemp1(void);
int16_t fanCtrlGetTemp2(void);

/*! true while the fans are running */
bool fanCtrlIsRunning(void);

#endif /* FAN_CTRL_H */
