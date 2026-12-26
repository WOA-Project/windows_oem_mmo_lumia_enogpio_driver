/*++

Module Name:

    resource_map.c

Abstract:

    Classification of translated CM resources into the GPIO and Serial-I2C connection lists
    (resource loop of original prepare hardware, 0x004094f4).

Environment:

    Kernel mode or host test, PASSIVE_LEVEL.

--*/

#include "resource_map.h"

/*++

Routine Description:

    Append a GPIO I/O or Serial-I2C connection ID to its list. Other resource types and other
    connection classes are ignored.

Arguments:

    map - Supplies the resource lists to update.

    resource - Supplies the type, connection class/type and 64-bit ID of one descriptor.

Return Value:

    EnogpioResourceStored, EnogpioResourceIgnored, or EnogpioResourceCapacityExceeded when the
    matching 30-entry list is already full.

--*/

ENOGPIO_RESOURCE_RESULT
enogpio_resource_map_add(
    ENOGPIO_RESOURCE_MAP *map,
    const ENOGPIO_RESOURCE_VIEW *resource
    )
{
    if (map == 0 || resource == 0)
    {
        return EnogpioResourceIgnored;
    }

    if (resource->type != ENOGPIO_CM_RESOURCE_TYPE_CONNECTION)
    {
        return EnogpioResourceIgnored;
    }

    if (resource->connection_class == ENOGPIO_GPIO_RESOURCE_CLASS &&
        resource->connection_type == ENOGPIO_GPIO_RESOURCE_TYPE)
    {
        if (map->gpio_resource_count >= ENOGPIO_RESOURCE_CAPACITY)
        {
            return EnogpioResourceCapacityExceeded;
        }

        map->gpio_resources[map->gpio_resource_count].id_low = resource->value_low;
        map->gpio_resources[map->gpio_resource_count].id_high = resource->value_high;
        ++map->gpio_resource_count;
        return EnogpioResourceStored;
    }

    if (resource->connection_class == ENOGPIO_SERIAL_RESOURCE_CLASS &&
        resource->connection_type == ENOGPIO_SERIAL_I2C_RESOURCE_TYPE)
    {
        if (map->serial_i2c_resource_count >= ENOGPIO_RESOURCE_CAPACITY)
        {
            return EnogpioResourceCapacityExceeded;
        }

        map->serial_i2c_resources[map->serial_i2c_resource_count].id_low = resource->value_low;
        map->serial_i2c_resources[map->serial_i2c_resource_count].id_high = resource->value_high;
        ++map->serial_i2c_resource_count;
        return EnogpioResourceStored;
    }

    return EnogpioResourceIgnored;
}
