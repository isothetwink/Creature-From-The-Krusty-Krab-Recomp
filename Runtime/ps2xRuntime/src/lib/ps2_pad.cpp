#include "runtime/ps2_pad.h"
#include "runtime/creature_input.h"
#include <cstring>

bool PSPadBackend::readState(int /*port*/, int /*slot*/, uint8_t *data, size_t size)
{
    if (!data || size < 32)
        return false;
    uint8_t controller[32];
    creature_input::readController(controller);
    std::memcpy(data, controller, sizeof(controller));
    return true;
}
