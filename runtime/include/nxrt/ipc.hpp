// HIPC/CMIF message codec. Pure data transformation, no kernel state: unit-testable byte for byte.
// Layout reference: switchbrew "IPC Marshalling".
//
//   word0: [15:0] type  [19:16] #X  [23:20] #A  [27:24] #B  [31:28] #W
//   word1: [9:0] raw data words (includes the alignment padding)  [13:10] receive-list flags
//          [31] handle descriptor present
//   handle descriptor: u32 {bit0 pid, [4:1] #copy, [8:5] #move}; u64 pid (if bit0); u32 copy[]; u32 move[]
//   X (pointer)   : 8 bytes  {u32: [5:0] counter lo, [8:6] addr[38:36], [11:9] counter hi, [15:12] addr[35:32],
//                              [31:16] size; u32 addr[31:0]}
//   A/B/W (map)   : 12 bytes {u32 size[31:0]; u32 addr[31:0]; u32: [1:0] flags, [4:2] addr[38:36],
//                              [27:24] size[35:32], [31:28] addr[35:32]}
//   raw data      : starts at the next 16-byte boundary of the message address
//   C (recv list) : 8 bytes  {u32 addr[31:0]; u32: [15:0] addr[47:32], [31:16] size}
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace nxrt {

enum IpcMessageType : uint32_t {
    IPC_Invalid = 0, IPC_LegacyRequest = 1, IPC_Close = 2, IPC_LegacyControl = 3, IPC_Request = 4,
    IPC_Control = 5, IPC_RequestWithContext = 6, IPC_ControlWithContext = 7,
};

struct IpcBufDesc {
    uint64_t addr = 0, size = 0;
    uint32_t flags = 0;     // A/B/W: transfer mode (0 normal, 1 non-secure, 3 non-device)
    uint32_t counter = 0;   // X: index into the receive list the client reserved
};

struct IpcMessage {
    uint32_t type = 0;
    uint32_t recv_list_flags = 0;
    bool has_pid = false;
    uint64_t pid = 0;
    std::vector<uint32_t> copy_handles, move_handles;
    std::vector<IpcBufDesc> x, a, b, w, c;
    std::vector<uint8_t> raw;          // raw data after alignment padding
};

// Parse the message stored at guest address `guest_addr` (bytes in `msg`, `size` bytes available).
bool ipc_parse(const uint8_t* msg, size_t size, uint64_t guest_addr, IpcMessage& out, std::string& err);

// Response being built by a service.
struct IpcResponse {
    std::vector<uint32_t> copy_handles, move_handles;
    std::vector<uint8_t> raw;          // complete raw section (e.g. SFCO header + payload), unpadded
};
// Serialise a response (type 0, no buffer descriptors) at guest address `guest_addr`.
// Returns the number of bytes written, 0 if it does not fit in `cap`.
size_t ipc_encode_response(const IpcResponse& r, uint64_t guest_addr, uint8_t* out, size_t cap);

// ---- CMIF (payload of type 4/6 requests and 5/7 control requests) --------------------------------
constexpr uint32_t kSfci = 0x49434653, kSfco = 0x4F434653;
enum DomainCmd : uint8_t { DOMAIN_SendMessage = 1, DOMAIN_Close = 2 };

struct CmifRequest {
    bool domain = false;
    uint8_t domain_cmd = DOMAIN_SendMessage;
    uint32_t object_id = 0;                 // domain only
    std::vector<uint32_t> in_objects;       // domain only: object ids passed as arguments
    uint32_t cmd_id = 0;                    // absent for DOMAIN_Close
    uint32_t token = 0;
    std::vector<uint8_t> payload;           // command arguments (raw minus headers)
};
// Decode the raw section of a request. `domain` selects the domain framing.
bool cmif_parse_request(const IpcMessage& m, bool domain, CmifRequest& out, std::string& err);

// TIPC (types >= 16, command id = type - 16, used by sm: since firmware 12): no SFCI/SFCO headers and no
// alignment padding; the request raw data is the plain argument block, the response raw data is the
// u32 result followed by the output block. The response keeps the request's type.
constexpr uint32_t kTipcFirstType = 16;
size_t ipc_encode_tipc_response(const IpcResponse& r, uint32_t type, uint32_t result, uint8_t* out, size_t cap);

// Build a CMIF response raw section: [domain out header] SFCO{result} payload [out object ids].
void cmif_build_response(IpcResponse& r, bool domain, uint32_t result, const std::vector<uint8_t>& payload,
                         const std::vector<uint32_t>& out_object_ids);

// Control commands (type 5)
enum ControlCmd : uint32_t {
    CTRL_ConvertCurrentObjectToDomain = 0, CTRL_CopyFromCurrentDomain = 1, CTRL_CloneCurrentObject = 2,
    CTRL_QueryPointerBufferSize = 3, CTRL_CloneCurrentObjectEx = 4,
};

} // namespace nxrt
