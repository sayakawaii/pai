/* Compiled as strict C99: the driver ABI must not depend on C++ or GNU C. */
#include <pai/drv/pai_drv.h>

typedef char pai_check_object_id_is_64bit[sizeof(pai_object_id_t) == 8 ? 1 : -1];
typedef char pai_check_custom_range[PAI_ATTR_CUSTOM_RANGE_START == 0x10000000 ? 1 : -1];

int pai_c99_header_check(void);

int pai_c99_header_check(void) {
    pai_attribute_t attr;
    pai_drv_api_t api;
    attr.id = PAI_ONU_ATTR_SERIAL_NUMBER;
    attr.value.sn.vendor_id[0] = 'A';
    api.api_version = PAI_API_VERSION;
    api.create_objects_bulk = 0;
    return (int)attr.id + (int)(api.api_version >> 16);
}
