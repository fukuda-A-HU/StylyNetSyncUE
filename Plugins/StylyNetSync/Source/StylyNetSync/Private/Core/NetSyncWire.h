// NetSyncWire.h
//
// Ported from STYLY-NetSync BinarySerializer.cs / DataStructure.cs / Information.cs
// (Apache-2.0), modified: Unity types replaced by plain std structs, exceptions replaced
// by return values, BinaryReader/Writer replaced by byte-vector helpers.
// Original: https://github.com/styly-dev/STYLY-NetSync (commit f9ec825, protocol v8).
//
// Engine-independent (std only). Wire coordinates stay in Unity space (meters, Y-up,
// left-handed); any UE conversion belongs to the UE layer, not here.
//
// All multi-byte values on the wire are little-endian. Float math is done in float32
// exactly like the C# implementation so that quantized output is byte-identical.

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace StylyNetSync {
namespace Wire {

// ---------------------------------------------------------------------------
// Constants
// ---------------------------------------------------------------------------

constexpr uint8_t PROTOCOL_VERSION = 8;

constexpr uint8_t MSG_CLIENT_TRANSFORM = 1;           // legacy
constexpr uint8_t MSG_ROOM_TRANSFORM = 2;             // legacy
constexpr uint8_t MSG_RPC = 3;
constexpr uint8_t MSG_RPC_SERVER = 4;                 // reserved
constexpr uint8_t MSG_RPC_CLIENT = 5;                 // reserved
constexpr uint8_t MSG_DEVICE_ID_MAPPING = 6;
constexpr uint8_t MSG_GLOBAL_VAR_SET = 7;
constexpr uint8_t MSG_GLOBAL_VAR_SYNC = 8;
constexpr uint8_t MSG_CLIENT_VAR_SET = 9;
constexpr uint8_t MSG_CLIENT_VAR_SYNC = 10;
constexpr uint8_t MSG_CLIENT_POSE = 11;
constexpr uint8_t MSG_ROOM_POSE = 12;
constexpr uint8_t MSG_OBJECT_POSE = 13;
constexpr uint8_t MSG_ROOM_OBJECTS = 14;
constexpr uint8_t MSG_OBJECT_OWNERSHIP_REQUEST = 15;
constexpr uint8_t MSG_OBJECT_OWNERSHIP_CHANGED = 16;
constexpr uint8_t MSG_OBJECT_OWNERSHIP_REJECTED = 17;
constexpr uint8_t MSG_CLIENT_VAR_CLEAR = 18;
constexpr uint8_t MSG_CLIENT_HELLO = 19;

constexpr uint8_t CLIENT_HELLO_FLAG_STEALTH = 0x01;

constexpr float ABS_POS_SCALE = 0.01f;
constexpr float LOCO_POS_SCALE = 0.01f;
constexpr float REL_POS_SCALE = 0.005f;
constexpr float PHYSICAL_YAW_SCALE = 0.1f;

// Quantized integer ranges (named QUANT_* to avoid the <cstdint> INT16_MIN macros).
constexpr int32_t QUANT_INT16_MIN = -32768;
constexpr int32_t QUANT_INT16_MAX = 32767;
constexpr int32_t QUANT_INT24_MIN = -(1 << 23);
constexpr int32_t QUANT_INT24_MAX = (1 << 23) - 1;

constexpr uint8_t ENCODING_PHYSICAL_YAW_ONLY = 1 << 0;
constexpr uint8_t ENCODING_RIGHT_REL_HEAD = 1 << 1;
constexpr uint8_t ENCODING_LEFT_REL_HEAD = 1 << 2;
constexpr uint8_t ENCODING_VIRTUAL_REL_HEAD = 1 << 3;
constexpr uint8_t ENCODING_PHYSICAL_IS_XRORIGIN_DELTA = 1 << 4;
constexpr uint8_t ENCODING_FLAGS_DEFAULT =
    ENCODING_PHYSICAL_YAW_ONLY | ENCODING_RIGHT_REL_HEAD | ENCODING_LEFT_REL_HEAD |
    ENCODING_VIRTUAL_REL_HEAD | ENCODING_PHYSICAL_IS_XRORIGIN_DELTA;

// 1/sqrt(2): the maximum magnitude of any non-largest component of a unit quaternion.
constexpr float QUAT_COMPONENT_MIN = -0.70710677f;
constexpr float QUAT_COMPONENT_MAX = 0.70710677f;

// Maximum virtual transforms per pose (encoder and decoder clamp to this).
constexpr int MAX_VIRTUAL_TRANSFORMS = 50;

// ---------------------------------------------------------------------------
// Math / data structures (Unity space)
// ---------------------------------------------------------------------------

/** Pose flag bits (the "flags" byte of a pose). Plain uint8_t constants. */
struct PoseFlags {
    static constexpr uint8_t Empty = 0;
    static constexpr uint8_t IsStealth = 1 << 0;
    static constexpr uint8_t PhysicalValid = 1 << 1;
    static constexpr uint8_t HeadValid = 1 << 2;
    static constexpr uint8_t RightValid = 1 << 3;
    static constexpr uint8_t LeftValid = 1 << 4;
    static constexpr uint8_t VirtualsValid = 1 << 5;
    static constexpr uint8_t MovingFloorLocal = 1 << 6;
};

struct Vec3 {
    float X = 0.0f;
    float Y = 0.0f;
    float Z = 0.0f;
    Vec3() = default;
    Vec3(float InX, float InY, float InZ) : X(InX), Y(InY), Z(InZ) {}
};

/** Quaternion (x, y, z, w). Default is identity. */
struct Quat {
    float X = 0.0f;
    float Y = 0.0f;
    float Z = 0.0f;
    float W = 1.0f;
    Quat() = default;
    Quat(float InX, float InY, float InZ, float InW) : X(InX), Y(InY), Z(InZ), W(InW) {}
};

/** Position + rotation. */
struct TransformData {
    Vec3 Position;
    Quat Rotation;
};

/**
 * One client's pose. Used both for sending (fill the fields, call SerializeClientPose)
 * and for receiving (filled by Deserialize from MSG_ROOM_POSE / MSG_CLIENT_POSE).
 * When received: Physical is reconstructed (see ReconstructPhysicalPose), hand/virtual
 * transforms are absolute (head + relative), invalid parts are zero/identity.
 */
struct ClientTransformData {
    std::string DeviceId;           // Not on the wire in MSG_ROOM_POSE; empty there.
    int ClientNo = 0;               // From MSG_ROOM_POSE; 0 if not assigned.
    double PoseTime = 0.0;          // Server monotonic seconds (MSG_ROOM_POSE only).
    double RelayBroadcastTime = 0.0;  // Not on the wire; caller may stamp on receive.
    uint16_t PoseSeq = 0;
    uint8_t Flags = PoseFlags::Empty;  // PoseFlags bits.
    Vec3 XrOriginDeltaPosition;     // XROrigin locomotion delta (meters).
    float XrOriginDeltaYaw = 0.0f;  // XROrigin yaw delta (degrees).
    TransformData Physical;
    TransformData Head;
    TransformData RightHand;
    TransformData LeftHand;
    std::vector<TransformData> Virtuals;
};

/** MSG_ROOM_POSE content. */
struct RoomTransformData {
    std::string RoomId;
    double BroadcastTime = 0.0;
    std::vector<ClientTransformData> Clients;
};

/** MSG_RPC content. TargetClientNos empty means broadcast. */
struct RpcMessage {
    int SenderClientNo = 0;
    std::string DeviceId;
    std::vector<int> TargetClientNos;
    std::string FunctionName;
    std::string ArgumentsJson;
};

struct DeviceIdMapping {
    int ClientNo = 0;
    std::string DeviceId;
    bool IsStealthMode = false;
};

/** MSG_DEVICE_ID_MAPPING content. */
struct DeviceIdMappingData {
    int ServerVersionMajor = 0;
    int ServerVersionMinor = 0;
    int ServerVersionPatch = 0;
    std::vector<DeviceIdMapping> Mappings;
};

struct ObjectStateData {
    uint32_t ObjectId = 0;
    int OwnerClientNo = 0;
    uint16_t PoseSeq = 0;
    double PoseTime = 0.0;
    Vec3 Position;
    Quat Rotation;
};

/** MSG_ROOM_OBJECTS content. */
struct RoomObjectsData {
    double BroadcastTime = 0.0;
    std::vector<ObjectStateData> Objects;
};

/** MSG_OBJECT_OWNERSHIP_CHANGED content. */
struct OwnershipChangedData {
    uint32_t ObjectId = 0;
    int NewOwnerClientNo = 0;
    int PreviousOwnerClientNo = 0;
};

/** MSG_OBJECT_OWNERSHIP_REJECTED content. */
struct OwnershipRejectedData {
    uint32_t ObjectId = 0;
    int CurrentOwnerClientNo = 0;
    uint8_t ReasonCode = 0;
};

/** One network variable entry in MSG_GLOBAL_VAR_SYNC / MSG_CLIENT_VAR_SYNC. */
struct NetworkVariableEntry {
    std::string Name;
    std::string Value;
    int LastWriterClientNo = 0;
};

/** MSG_GLOBAL_VAR_SYNC content. */
struct GlobalVarSyncData {
    std::vector<NetworkVariableEntry> Variables;
};

/** Variables of one client inside MSG_CLIENT_VAR_SYNC (wire order preserved). */
struct ClientVariables {
    int ClientNo = 0;
    std::vector<NetworkVariableEntry> Variables;
};

/** MSG_CLIENT_VAR_SYNC content. */
struct ClientVarSyncData {
    std::vector<ClientVariables> Clients;
};

// Client-originated messages (the Unity client never decodes these, but they are
// decodable here for loopback tests and fake servers).

struct GlobalVarSetData {
    uint16_t SenderClientNo = 0;
    std::string DeviceId;
    std::string VariableName;   // Truncated to 64 UTF-16 units on encode.
    std::string VariableValue;  // Truncated to 1024 UTF-16 units on encode.
};

struct ClientVarSetData {
    uint16_t SenderClientNo = 0;
    std::string DeviceId;
    uint16_t TargetClientNo = 0;
    std::string VariableName;
    std::string VariableValue;
};

struct ClientVarClearData {
    uint16_t SenderClientNo = 0;
    std::string DeviceId;
};

struct ClientHelloData {
    std::string DeviceId;
    uint8_t Flags = 0;
    bool IsStealthMode = false;
};

struct ObjectPoseData {
    std::string DeviceId;
    uint32_t ObjectId = 0;
    uint16_t PoseSeq = 0;
    Vec3 Position;
    Quat Rotation;
};

struct ObjectOwnershipRequestData {
    std::string DeviceId;
    uint8_t OperationType = 0;
    uint32_t ObjectId = 0;
};

// ---------------------------------------------------------------------------
// Serialization (all append to Out; Out is never cleared)
// ---------------------------------------------------------------------------

/** MSG_CLIENT_POSE (transform lane). Flags are sanitized exactly like C#. */
void SerializeClientPose(std::vector<uint8_t>& Out, const ClientTransformData& In);

/** MSG_CLIENT_HELLO (control lane). DeviceId is truncated to 255 bytes. */
void SerializeClientHello(std::vector<uint8_t>& Out, const std::string& DeviceId, bool IsStealth);

/** Legacy stealth handshake sent as a MSG_CLIENT_POSE with only IsStealth set. */
void SerializeStealthHandshake(std::vector<uint8_t>& Out, const std::string& DeviceId);

/** MSG_OBJECT_POSE (transform lane): pose of an object owned by this client. */
void SerializeObjectPose(std::vector<uint8_t>& Out, const std::string& DeviceId, uint32_t ObjectId,
                         uint16_t PoseSeq, const Vec3& Position, const Quat& Rotation);

/** MSG_OBJECT_OWNERSHIP_REQUEST (control lane). OperationType: request/release as defined by the server. */
void SerializeObjectOwnershipRequest(std::vector<uint8_t>& Out, const std::string& DeviceId,
                                     uint8_t OperationType, uint32_t ObjectId);

/**
 * MSG_RPC. Returns false (and leaves Out unchanged) where C# throws: device id > 255 bytes,
 * function name > 255 bytes, more than 255 targets, target out of 0..65535, or arguments
 * JSON > 65535 bytes. OutError (optional) receives a short reason.
 */
bool SerializeRpcMessage(std::vector<uint8_t>& Out, const RpcMessage& In, std::string* OutError = nullptr);

/** MSG_GLOBAL_VAR_SET (control lane). Name/value are truncated to 64/1024 UTF-16 units like C#. */
void SerializeGlobalVarSet(std::vector<uint8_t>& Out, const GlobalVarSetData& In);

/** MSG_CLIENT_VAR_SET (control lane). */
void SerializeClientVarSet(std::vector<uint8_t>& Out, const ClientVarSetData& In);

/** MSG_CLIENT_VAR_CLEAR (control lane). */
void SerializeClientVarClear(std::vector<uint8_t>& Out, const ClientVarClearData& In);

// Server-originated messages. The Unity client never encodes these; they exist for
// tests, loopback and fake servers (they mirror the Python server's serializers).

void SerializeRoomPose(std::vector<uint8_t>& Out, const RoomTransformData& In);
void SerializeDeviceIdMapping(std::vector<uint8_t>& Out, const DeviceIdMappingData& In);
void SerializeGlobalVarSync(std::vector<uint8_t>& Out, const GlobalVarSyncData& In);
void SerializeClientVarSync(std::vector<uint8_t>& Out, const ClientVarSyncData& In);
void SerializeRoomObjects(std::vector<uint8_t>& Out, const RoomObjectsData& In);
void SerializeObjectOwnershipChanged(std::vector<uint8_t>& Out, const OwnershipChangedData& In);
void SerializeObjectOwnershipRejected(std::vector<uint8_t>& Out, const OwnershipRejectedData& In);

// ---------------------------------------------------------------------------
// Deserialization
// ---------------------------------------------------------------------------

/** Which member of DecodedMessage is valid. */
enum class MessageKind : uint8_t {
    Invalid = 0,
    ClientPose,
    RoomPose,
    Rpc,
    DeviceIdMapping,
    GlobalVarSet,
    GlobalVarSync,
    ClientVarSet,
    ClientVarSync,
    ClientVarClear,
    ObjectPose,
    RoomObjects,
    ObjectOwnershipRequest,
    ObjectOwnershipChanged,
    ObjectOwnershipRejected,
    ClientHello,
};

/**
 * Result of Deserialize. Only the member matching Kind is meaningful.
 * Messages the Unity client receives: RoomPose, Rpc, DeviceIdMapping, GlobalVarSync,
 * ClientVarSync, RoomObjects, ObjectOwnershipChanged, ObjectOwnershipRejected.
 * The remaining kinds are client-originated and decoded only for tests/fake servers.
 */
struct DecodedMessage {
    uint8_t MessageType = 0;  // First byte of the payload (set whenever at least 1 byte exists).
    MessageKind Kind = MessageKind::Invalid;

    RoomTransformData RoomPose;
    RpcMessage Rpc;
    DeviceIdMappingData DeviceIdMapping;
    GlobalVarSyncData GlobalVarSync;
    ClientVarSyncData ClientVarSync;
    RoomObjectsData RoomObjects;
    OwnershipChangedData OwnershipChanged;
    OwnershipRejectedData OwnershipRejected;

    ClientTransformData ClientPose;
    GlobalVarSetData GlobalVarSet;
    ClientVarSetData ClientVarSet;
    ClientVarClearData ClientVarClear;
    ObjectPoseData ObjectPose;
    ObjectOwnershipRequestData OwnershipRequest;
    ClientHelloData ClientHello;
};

/**
 * Decode one payload (a single ZMQ payload frame, without the roomId frame).
 * Returns true and sets Out.Kind on success. Returns false (Out.Kind == Invalid) for empty
 * input, unknown/unsupported message types, protocol version mismatch (where the C#
 * decoder throws) and truncated/malformed data. Never reads out of range, never throws.
 * Trailing bytes after a complete message are ignored (like C#). OutError is optional.
 * Strings are returned as raw UTF-8 bytes (invalid sequences are not replaced).
 */
bool Deserialize(const uint8_t* Data, size_t Size, DecodedMessage& Out, std::string* OutError = nullptr);

// ---------------------------------------------------------------------------
// Helpers (exposed for client logic)
// ---------------------------------------------------------------------------

/** Mathf.DeltaAngle equivalent (degrees, result in (-180, 180]). */
float DeltaAngle(float Current, float Target);

/** Mathf.DeltaAngle(0, Yaw). */
float NormalizeYawDegrees(float Yaw);

/** Quaternion.Normalize with the C# guard: zero/non-finite quaternion becomes identity. */
Quat NormalizeQuaternionSafe(const Quat& Rotation);

/** Hamilton product Lhs * Rhs (Unity operator*). */
Quat QuaternionMultiply(const Quat& Lhs, const Quat& Rhs);

/** Conjugate (inverse of a unit quaternion). */
Quat QuaternionInverse(const Quat& Rotation);

/** Quaternion.Euler(0, YawDegrees, 0). */
Quat QuaternionFromYawDegrees(float YawDegrees);

/** Rotate a vector by a quaternion (Unity Quaternion * Vector3). */
Vec3 RotateVector(const Quat& Rotation, const Vec3& V);

/** Yaw (rotation around Y) in degrees from a quaternion, as used by the pose encoder. */
float QuaternionToYawDegrees(const Quat& Rotation);

/** Pose flags with relative parts cleared when HeadValid is not set. */
uint8_t SanitizePoseFlags(uint8_t Flags);

/** Encoding flags byte written for the given (sanitized) pose flags. */
uint8_t ComputeEncodingFlags(uint8_t Flags);

/** Quantize to int16 with clamping (round-half-to-even). Scale <= 0 gives 0. */
int16_t QuantizeSigned(float Value, float Scale);

/** Quantize to int24 range with clamping. Scale <= 0 gives 0. */
int32_t QuantizeSignedInt24(float Value, float Scale);

/** Smallest-three 32-bit quaternion compression / decompression. */
uint32_t CompressQuaternionSmallestThree(const Quat& Rotation);
Quat DecompressQuaternionSmallestThree(uint32_t Packed);

/**
 * Reconstruct the physical HMD pose of a remote client from its world-space head pose and
 * XROrigin delta (the non-MovingFloorLocal case of the decoder). Yaw-only rotation.
 */
void ReconstructPhysicalPose(const Vec3& HeadPosition, const Quat& HeadRotation, const Vec3& XrOriginDeltaPosition,
                             float XrOriginDeltaYaw, TransformData& OutPhysical);

/**
 * XROrigin delta from the physical offset (P0, Yaw0Degrees) and the current XROrigin
 * (P1, Yaw1Degrees): same math as NetSyncManager.ComputeXrOriginDelta.
 */
void ComputeXrOriginDelta(const Vec3& P0, float Yaw0Degrees, const Vec3& P1, float Yaw1Degrees, Vec3& OutT,
                          float& OutDeltaYawDegrees);

/**
 * FNV-1a hash of the quantized pose payload (pose sequence and device id excluded).
 * Used to suppress sending unchanged poses.
 */
uint64_t ComputePoseSignature(const ClientTransformData& Data);

/** Information.ParseVersion: "0.7.5" / "1.2.3-beta" -> (major, minor, patch); invalid -> (0,0,0). */
void ParseVersion(const std::string& VersionStr, int& OutMajor, int& OutMinor, int& OutPatch);

/**
 * Information.IsVersionCompatible with the client version string passed in
 * (the Unity side reads it from a Resources text asset). Major and minor must match;
 * unknown (0.0.x) on either side is treated as compatible.
 */
bool IsVersionCompatible(const std::string& ClientVersion, int ServerMajor, int ServerMinor, int ServerPatch);

}  // namespace Wire
}  // namespace StylyNetSync
