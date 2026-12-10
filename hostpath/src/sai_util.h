// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <pai/hostpath/sai.h>

extern "C" {
#include <sai.h>
}

namespace pai::hostpath::detail {

inline pai_status_t to_pai(sai_status_t s) {
    switch (s) {
    case SAI_STATUS_SUCCESS: return PAI_STATUS_SUCCESS;
    case SAI_STATUS_NOT_SUPPORTED:
    case SAI_STATUS_NOT_IMPLEMENTED: return PAI_STATUS_NOT_SUPPORTED;
    case SAI_STATUS_NO_MEMORY: return PAI_STATUS_NO_MEMORY;
    case SAI_STATUS_INSUFFICIENT_RESOURCES:
    case SAI_STATUS_TABLE_FULL: return PAI_STATUS_TABLE_FULL;
    case SAI_STATUS_INVALID_PARAMETER: return PAI_STATUS_INVALID_PARAMETER;
    case SAI_STATUS_ITEM_ALREADY_EXISTS: return PAI_STATUS_ITEM_ALREADY_EXISTS;
    case SAI_STATUS_ITEM_NOT_FOUND: return PAI_STATUS_ITEM_NOT_FOUND;
    case SAI_STATUS_OBJECT_IN_USE: return PAI_STATUS_OBJECT_IN_USE;
    default:
        if (SAI_STATUS_IS_ATTR_NOT_SUPPORTED(s) || SAI_STATUS_IS_ATTR_NOT_IMPLEMENTED(s))
            return PAI_STATUS_NOT_SUPPORTED;
        if (SAI_STATUS_IS_INVALID_ATTR_VALUE(s)) return PAI_STATUS_INVALID_ATTR_VALUE;
        return PAI_STATUS_FAILURE;
    }
}

template <class T>
T* query(const SaiSwitch& sw, sai_api_t api) {
    return static_cast<T*>(sw.api(api));
}

inline sai_attribute_t attr(sai_attr_id_t id) {
    sai_attribute_t a{};
    a.id = id;
    return a;
}

}  // namespace pai::hostpath::detail
