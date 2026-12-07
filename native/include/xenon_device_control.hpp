#pragma once

#include "guest_memory.hpp"
#include "xenon_vfs.hpp"
#include <cstdint>

namespace x360 {

// Identified Xbox 360 / NT Device IOCTL codes
// 0x00024400 = CTL_CODE(FILE_DEVICE_CD_ROM(0x02), 0x100, METHOD_BUFFERED(0), FILE_READ_ACCESS(1))
constexpr uint32_t kIoctlImageCheckVerify = 0x00024400U;

struct DeviceIoControlRequest {
    uint32_t file_handle = 0;
    uint32_t event_handle = 0;
    uint32_t apc_routine = 0;
    uint32_t apc_context = 0;
    uint32_t iosb_ptr = 0;
    uint32_t io_control_code = 0;
    uint32_t input_buffer = 0;
    uint32_t input_length = 0;
    uint32_t output_buffer = 0;
    uint32_t output_length = 0;
};

struct DeviceIoControlResult {
    uint32_t nt_status = 0;
    uint32_t information = 0;
};

class XenonDeviceControl {
public:
    static DeviceIoControlResult dispatch(XenonVfs& vfs, GuestMemory& mem, const DeviceIoControlRequest& req);

private:
    static DeviceIoControlResult handle_image_device(const DeviceIoControlRequest& req, GuestMemory& mem);
    static DeviceIoControlResult handle_disk_device(const DeviceIoControlRequest& req, GuestMemory& mem);
};

} // namespace x360
