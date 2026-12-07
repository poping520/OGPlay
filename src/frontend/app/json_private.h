#pragma once
#include "ogplay/app/json.h"
#include "ogplay/base/json.h"

namespace ogplay::app {
struct JsonAccess {
    static JsonValue Wrap(base::JsonValue value);
};
}  // namespace ogplay::app
