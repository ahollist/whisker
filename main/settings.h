#ifndef _SETTINGS_H
#define _SETTINGS_H

#include "env.h"

#define I2C_HOST  0
#define I2C_CLOCK_HZ    (400 * 1000)
#define PIN_NUM_SDA           5
#define PIN_NUM_SCL           6
#define PIN_NUM_RST           -1    
#define I2C_PANEL_ADDR           0x3C

//  horizontal and vertical
#define LCD_H_RES              128
#define LCD_V_RES              64
// Actual size of the panel in pixels
#define ACTUAL_H               70
#define ACTUAL_V               40
// Bit number used to represent command and parameter
#define LCD_CMD_BITS           8
#define LCD_PARAM_BITS         8



#endif //_SETTINGS_H