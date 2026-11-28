#include "xenon_device_control.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <string>

namespace x360 {
namespace {

constexpr uint32_t kStatusSuccess              = 0x00000000U;
constexpr uint32_t kStatusInvalidHandle        = 0xC0000008U;
constexpr uint32_t kStatusInvalidParameter     = 0xC000000DU;
constexpr uint32_t kStatusInvalidDeviceRequest = 0xC0000010U;
constexpr uint32_t kStatusAccessViolation      = 0xC0000005U;

std::string to_lower_ascii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

bool validate_guest_buffer(const GuestMemory& mem, uint32_t addr, uint32_t len, bool write_access) {
    if (len == 0) {
        return true;
    }
    if (addr == 0) {
        return false;
    }
    std::vector<uint8_t> probe(std::min<uint32_t>(len, 64U));
    if (!mem.read_bytes(addr, probe.data(), static_cast<uint32_t>(probe.size()))) {
        return false;
    }
    if (write_access) {
        // Check end byte as well when length > 64
        uint8_t tail = 0;
        if (len > 64 && !mem.read_bytes(addr + len - 1, &tail, 1)) {
            return false;
        }
    }
    return true;
}

} // namespace

DeviceIoControlResult XenonDeviceControl::dispatch(XenonVfs& vfs, GuestMemory& mem, const DeviceIoControlRequest& req) {
    if (!vfs.is_valid_handle(req.file_handle)) {
        std::fprintf(stderr, "[IOCTL] NtDeviceIoControlFile invalid handle=0x%X ioctl=0x%08X status=0x%08X\n",
                     req.file_handle, req.io_control_code, kStatusInvalidHandle);
        return {kStatusInvalidHandle, 0};
    }

    if (!validate_guest_buffer(mem, req.input_buffer, req.input_length, false) ||
        !validate_guest_buffer(mem, req.output_buffer, req.output_length, true)) {
        std::fprintf(stderr, "[IOCTL] NtDeviceIoControlFile invalid buffer handle=0x%X ioctl=0x%08X status=0x%08X\n",
                     req.file_handle, req.io_control_code, kStatusAccessViolation);
        return {kStatusAccessViolation, 0};
    }

    const std::string vpath = vfs.get_handle_virtual_path(req.file_handle);
    const std::string vpath_lower = to_lower_ascii(vpath);

    DeviceIoControlResult res{kStatusInvalidDeviceRequest, 0};
    if (vpath_lower.rfind("\\device\\image", 0) == 0) {
        res = handle_image_device(req, mem);
    } else {
        std::fprintf(stderr, "[IOCTL] Unsupported device='%s' ioctl=0x%08X status=0x%08X\n",
                     vpath.c_str(), req.io_control_code, kStatusInvalidDeviceRequest);
    }

    if (req.iosb_ptr != 0) {
        if (!mem.write_be32(req.iosb_ptr + 0x00, res.nt_status) ||
            !mem.write_be32(req.iosb_ptr + 0x04, res.information)) {
            return {kStatusInvalidParameter, 0};
        }
    }

    return res;
}

DeviceIoControlResult XenonDeviceControl::handle_image_device(const DeviceIoControlRequest& req, GuestMemory& /*mem*/) {
    switch (req.io_control_code) {
    case kIoctlImageCheckVerify:
        // Media/image presence verification on \Device\Image (expects 0-byte input/output)
        if (req.input_length != 0 || req.output_length != 0) {
            return {kStatusInvalidParameter, 0};
        }
        std::fprintf(stderr, "[IOCTL] \\Device\\Image ioctl=0x%08X (CheckVerify) handle=0x%X status=0x%08X\n",
                     req.io_control_code, req.file_handle, kStatusSuccess);
        return {kStatusSuccess, 0};

    default:
        std::fprintf(stderr, "[IOCTL] \\Device\\Image unknown ioctl=0x%08X handle=0x%X status=0x%08X\n",
                     req.io_control_code, req.file_handle, kStatusInvalidDeviceRequest);
        return {kStatusInvalidDeviceRequest, 0};
    }
}

} // namespace x360
