/*++

Module Name:

    resource_map.h

Abstract:

    Portable model of the connection-resource bookkeeping performed by the original
    EvtDevicePrepareHardware (0x004094f4). It is kept free of kernel headers so that it can be
    exercised by host tests.

    The map reproduces the original context bytes 0x004-0x1ef: two counts, an unused word, and
    two 30-entry tables of 64-bit connection IDs. The original loop has no capacity check; the
    recovery reports overflow instead of overwriting the adjacent context fields.

--*/

#ifndef ENOGPIO_RESOURCE_MAP_H
#define ENOGPIO_RESOURCE_MAP_H

#include <stdint.h>

//
// CM_PARTIAL_RESOURCE_DESCRIPTOR types and connection class/type pairs recognized by the
// original (CmResourceTypeMemory, CmResourceTypeConnection, CM_RESOURCE_CONNECTION_CLASS_*).
//

#define ENOGPIO_CM_RESOURCE_TYPE_MEMORY 3U
#define ENOGPIO_CM_RESOURCE_TYPE_CONNECTION 0x84U
#define ENOGPIO_GPIO_RESOURCE_CLASS 1U          // CM_RESOURCE_CONNECTION_CLASS_GPIO
#define ENOGPIO_GPIO_RESOURCE_TYPE 2U           // CM_RESOURCE_CONNECTION_TYPE_GPIO_IO
#define ENOGPIO_SERIAL_RESOURCE_CLASS 2U        // CM_RESOURCE_CONNECTION_CLASS_SERIAL
#define ENOGPIO_SERIAL_I2C_RESOURCE_TYPE 1U     // CM_RESOURCE_CONNECTION_TYPE_SERIAL_I2C
#define ENOGPIO_RESOURCE_CAPACITY 30U

typedef struct enogpio_gpio_resource
{
    uint32_t id_low;
    uint32_t id_high;
} ENOGPIO_GPIO_RESOURCE;

typedef struct enogpio_serial_i2c_resource
{
    uint32_t id_low;
    uint32_t id_high;
} ENOGPIO_SERIAL_I2C_RESOURCE;

typedef struct enogpio_resource_map
{
    uint32_t gpio_resource_count;                                          // context 0x004
    uint32_t serial_i2c_resource_count;                                    // context 0x008
    uint32_t reserved;                                                     // context 0x00c
    ENOGPIO_GPIO_RESOURCE gpio_resources[ENOGPIO_RESOURCE_CAPACITY];       // context 0x010
    ENOGPIO_SERIAL_I2C_RESOURCE serial_i2c_resources[ENOGPIO_RESOURCE_CAPACITY]; // context 0x100
} ENOGPIO_RESOURCE_MAP;

//
// Fields of one translated descriptor that the classifier consumes. For a connection the value
// halves are Connection.IdLowPart/IdHighPart; they are zero for every other type.
//

typedef struct enogpio_resource_view
{
    uint32_t type;
    uint32_t connection_class;
    uint32_t connection_type;
    uint32_t value_low;
    uint32_t value_high;
} ENOGPIO_RESOURCE_VIEW;

typedef enum enogpio_resource_result
{
    EnogpioResourceIgnored = 0,
    EnogpioResourceStored = 1,
    EnogpioResourceCapacityExceeded = -1
} ENOGPIO_RESOURCE_RESULT;

ENOGPIO_RESOURCE_RESULT
enogpio_resource_map_add(
    ENOGPIO_RESOURCE_MAP *map,
    const ENOGPIO_RESOURCE_VIEW *resource
    );

#endif // ENOGPIO_RESOURCE_MAP_H
