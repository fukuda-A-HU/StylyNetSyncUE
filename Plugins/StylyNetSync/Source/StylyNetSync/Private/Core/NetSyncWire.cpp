// NetSyncWire.cpp
//
// Ported from STYLY-NetSync BinarySerializer.cs / DataStructure.cs / Information.cs
// (Apache-2.0), modified: Unity types replaced by plain std structs, exceptions replaced
// by return values, BinaryReader/Writer replaced by byte-vector helpers.
// Original: https://github.com/styly-dev/STYLY-NetSync (commit f9ec825, protocol v8).

#include "NetSyncWire.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace StylyNetSync {
namespace Wire {
namespace {

// ---------------------------------------------------------------------------
// Little-endian writers
// ---------------------------------------------------------------------------

void PutU8(std::vector<uint8_t>& Out, uint8_t V) { Out.push_back(V); }

void PutU16(std::vector<uint8_t>& Out, uint16_t V) {
    Out.push_back(static_cast<uint8_t>(V & 0xFFu));
    Out.push_back(static_cast<uint8_t>((V >> 8) & 0xFFu));
}

void PutI16(std::vector<uint8_t>& Out, int16_t V) { PutU16(Out, static_cast<uint16_t>(V)); }

void PutU32(std::vector<uint8_t>& Out, uint32_t V) {
    for (int I = 0; I < 4; ++I) {
        Out.push_back(static_cast<uint8_t>((V >> (8 * I)) & 0xFFu));
    }
}

void PutF64(std::vector<uint8_t>& Out, double V) {
    uint64_t Bits = 0;
    std::memcpy(&Bits, &V, sizeof(Bits));
    for (int I = 0; I < 8; ++I) {
        Out.push_back(static_cast<uint8_t>((Bits >> (8 * I)) & 0xFFu));
    }
}

void PutInt24(std::vector<uint8_t>& Out, int32_t Value) {
    int32_t Clamped = Value;
    if (Clamped > QUANT_INT24_MAX) {
        Clamped = QUANT_INT24_MAX;
    }
    if (Clamped < QUANT_INT24_MIN) {
        Clamped = QUANT_INT24_MIN;
    }
    const uint32_t U = static_cast<uint32_t>(Clamped) & 0xFFFFFFu;
    Out.push_back(static_cast<uint8_t>(U & 0xFFu));
    Out.push_back(static_cast<uint8_t>((U >> 8) & 0xFFu));
    Out.push_back(static_cast<uint8_t>((U >> 16) & 0xFFu));
}

void PutBytes(std::vector<uint8_t>& Out, const std::string& S, size_t Len) {
    Out.insert(Out.end(), S.begin(), S.begin() + static_cast<std::ptrdiff_t>(Len));
}

// Length-prefixed (1 byte) string, truncated to 255 bytes (device id behaviour).
void PutString8Truncated(std::vector<uint8_t>& Out, const std::string& S) {
    const size_t Len = (std::min)(S.size(), static_cast<size_t>(255));
    PutU8(Out, static_cast<uint8_t>(Len));
    PutBytes(Out, S, Len);
}

// Length-prefixed (1 byte) string; the caller guarantees S.size() <= 255.
void PutString8(std::vector<uint8_t>& Out, const std::string& S) {
    PutU8(Out, static_cast<uint8_t>(S.size()));
    PutBytes(Out, S, S.size());
}

// Length-prefixed (2 bytes) string; the caller guarantees S.size() <= 65535.
void PutString16(std::vector<uint8_t>& Out, const std::string& S) {
    PutU16(Out, static_cast<uint16_t>(S.size()));
    PutBytes(Out, S, S.size());
}

size_t Utf8SequenceLength(uint8_t Lead) {
    if (Lead < 0x80) {
        return 1;
    }
    if ((Lead >> 5) == 0x06) {
        return 2;
    }
    if ((Lead >> 4) == 0x0E) {
        return 3;
    }
    if ((Lead >> 3) == 0x1E) {
        return 4;
    }
    return 1;
}

// C# `s.Substring(0, max)` counts UTF-16 code units. A 4-byte UTF-8 sequence is 2 units;
// cutting between the two leaves a lone surrogate, which UTF8.GetBytes writes as U+FFFD.
std::string TruncateUtf16Units(const std::string& S, size_t MaxUnits) {
    if (S.size() <= MaxUnits) {
        return S;  // units <= bytes, so nothing to cut
    }
    std::string Result;
    size_t Units = 0;
    size_t I = 0;
    while (I < S.size()) {
        size_t Len = Utf8SequenceLength(static_cast<uint8_t>(S[I]));
        if (I + Len > S.size()) {
            Len = S.size() - I;
        }
        const size_t SeqUnits = (Len == 4) ? 2 : 1;
        if (Units + SeqUnits > MaxUnits) {
            if (Len == 4 && Units + 1 == MaxUnits) {
                Result.push_back(static_cast<char>(0xEF));
                Result.push_back(static_cast<char>(0xBF));
                Result.push_back(static_cast<char>(0xBD));
            }
            break;
        }
        Result.append(S, I, Len);
        Units += SeqUnits;
        I += Len;
    }
    return Result;
}

// Python's `s[:max]` counts code points (used only by the server-side encoders).
std::string TruncateCodePoints(const std::string& S, size_t MaxCodePoints) {
    if (S.size() <= MaxCodePoints) {
        return S;
    }
    std::string Result;
    size_t Count = 0;
    size_t I = 0;
    while (I < S.size() && Count < MaxCodePoints) {
        size_t Len = Utf8SequenceLength(static_cast<uint8_t>(S[I]));
        if (I + Len > S.size()) {
            Len = S.size() - I;
        }
        Result.append(S, I, Len);
        ++Count;
        I += Len;
    }
    return Result;
}

// ---------------------------------------------------------------------------
// Bounds-checked little-endian reader. After the first failure every read returns 0.
// ---------------------------------------------------------------------------

class Reader {
public:
    Reader(const uint8_t* InData, size_t InSize) : Data(InData), Size(InSize) {}

    bool Failed() const { return bFailed; }

    uint8_t U8() {
        if (!Need(1)) {
            return 0;
        }
        return Data[Pos++];
    }

    uint16_t U16() {
        if (!Need(2)) {
            return 0;
        }
        const uint16_t V = static_cast<uint16_t>(Data[Pos] | (Data[Pos + 1] << 8));
        Pos += 2;
        return V;
    }

    int16_t I16() { return static_cast<int16_t>(U16()); }

    uint32_t U32() {
        if (!Need(4)) {
            return 0;
        }
        uint32_t V = 0;
        for (size_t I = 0; I < 4; ++I) {
            V |= static_cast<uint32_t>(Data[Pos + I]) << (8 * I);
        }
        Pos += 4;
        return V;
    }

    double F64() {
        if (!Need(8)) {
            return 0.0;
        }
        uint64_t Bits = 0;
        for (size_t I = 0; I < 8; ++I) {
            Bits |= static_cast<uint64_t>(Data[Pos + I]) << (8 * I);
        }
        Pos += 8;
        double V = 0.0;
        std::memcpy(&V, &Bits, sizeof(V));
        return V;
    }

    int32_t I24() {
        if (!Need(3)) {
            return 0;
        }
        uint32_t V = static_cast<uint32_t>(Data[Pos]) | (static_cast<uint32_t>(Data[Pos + 1]) << 8) |
                     (static_cast<uint32_t>(Data[Pos + 2]) << 16);
        Pos += 3;
        if ((V & 0x800000u) != 0) {
            V |= 0xFF000000u;
        }
        return static_cast<int32_t>(V);
    }

    std::string Bytes(size_t Len) {
        if (!Need(Len)) {
            return std::string();
        }
        std::string S(reinterpret_cast<const char*>(Data + Pos), Len);
        Pos += Len;
        return S;
    }

    std::string String8() {
        const size_t Len = U8();
        return Bytes(Len);
    }

    std::string String16() {
        const size_t Len = U16();
        return Bytes(Len);
    }

    void Skip(size_t Len) {
        if (Need(Len)) {
            Pos += Len;
        }
    }

private:
    bool Need(size_t Len) {
        if (bFailed || Len > Size - Pos) {
            bFailed = true;
            return false;
        }
        return true;
    }

    const uint8_t* Data;
    size_t Size;
    size_t Pos = 0;
    bool bFailed = false;
};

bool SetError(std::string* OutError, const char* Message) {
    if (OutError != nullptr) {
        *OutError = Message;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Number helpers (float32 math, same operation order as the C# source)
// ---------------------------------------------------------------------------

constexpr float RAD2DEG = 57.29578f;

float ClampFloat(float V, float Lo, float Hi) {
    if (V < Lo) {
        return Lo;
    }
    if (V > Hi) {
        return Hi;
    }
    return V;
}

// Mathf.RoundToInt (round half to even) with saturation to [Lo, Hi]. NaN gives 0.
// C# casts the rounded double to int (overflow is platform dependent there); we saturate.
int32_t RoundToIntSaturated(float F, int32_t Lo, int32_t Hi) {
    if (F != F) {
        return 0;
    }
    const float R = std::nearbyint(F);
    if (R >= static_cast<float>(Hi)) {
        return Hi;
    }
    if (R <= static_cast<float>(Lo)) {
        return Lo;
    }
    return static_cast<int32_t>(R);
}

Vec3 SubVec(const Vec3& A, const Vec3& B) { return Vec3(A.X - B.X, A.Y - B.Y, A.Z - B.Z); }
Vec3 AddVec(const Vec3& A, const Vec3& B) { return Vec3(A.X + B.X, A.Y + B.Y, A.Z + B.Z); }

Vec3 QuantizedToVec3(int32_t X, int32_t Y, int32_t Z, float Scale) {
    return Vec3(static_cast<float>(X) * Scale, static_cast<float>(Y) * Scale, static_cast<float>(Z) * Scale);
}

// ---------------------------------------------------------------------------
// FNV-1a helpers
// ---------------------------------------------------------------------------

constexpr uint64_t FNV_PRIME = 1099511628211ULL;

void HashByte(uint64_t& Hash, uint8_t V) {
    Hash ^= V;
    Hash *= FNV_PRIME;
}

void HashShort(uint64_t& Hash, int16_t Value) {
    const uint16_t U = static_cast<uint16_t>(Value);
    HashByte(Hash, static_cast<uint8_t>(U & 0xFFu));
    HashByte(Hash, static_cast<uint8_t>((U >> 8) & 0xFFu));
}

void HashUInt(uint64_t& Hash, uint32_t Value) {
    for (int I = 0; I < 4; ++I) {
        HashByte(Hash, static_cast<uint8_t>((Value >> (8 * I)) & 0xFFu));
    }
}

void HashInt24(uint64_t& Hash, int32_t Value) {
    const uint32_t U = static_cast<uint32_t>(Value) & 0xFFFFFFu;
    HashByte(Hash, static_cast<uint8_t>(U & 0xFFu));
    HashByte(Hash, static_cast<uint8_t>((U >> 8) & 0xFFu));
    HashByte(Hash, static_cast<uint8_t>((U >> 16) & 0xFFu));
}

// ---------------------------------------------------------------------------
// Pose body (shared by MSG_CLIENT_POSE and MSG_ROOM_POSE)
// ---------------------------------------------------------------------------

struct PoseFlagBits {
    bool PhysicalValid;
    bool HeadValid;
    bool RightValid;
    bool LeftValid;
    bool VirtualValid;
    bool MovingFloorLocal;
};

PoseFlagBits DecodeFlagBits(uint8_t Flags) {
    PoseFlagBits B;
    B.PhysicalValid = (Flags & PoseFlags::PhysicalValid) != 0;
    B.HeadValid = (Flags & PoseFlags::HeadValid) != 0;
    B.RightValid = B.HeadValid && ((Flags & PoseFlags::RightValid) != 0);
    B.LeftValid = B.HeadValid && ((Flags & PoseFlags::LeftValid) != 0);
    B.VirtualValid = B.HeadValid && ((Flags & PoseFlags::VirtualsValid) != 0);
    B.MovingFloorLocal = (Flags & PoseFlags::MovingFloorLocal) != 0;
    return B;
}

void PutRelative(std::vector<uint8_t>& Out, const TransformData& T, const Vec3& HeadPosition, const Quat& HeadRot) {
    const Vec3 RelPos = SubVec(T.Position, HeadPosition);
    const Quat Rot = NormalizeQuaternionSafe(T.Rotation);
    const Quat RelRot = QuaternionMultiply(QuaternionInverse(HeadRot), Rot);
    PutI16(Out, QuantizeSigned(RelPos.X, REL_POS_SCALE));
    PutI16(Out, QuantizeSigned(RelPos.Y, REL_POS_SCALE));
    PutI16(Out, QuantizeSigned(RelPos.Z, REL_POS_SCALE));
    PutU32(Out, CompressQuaternionSmallestThree(RelRot));
}

void HashRelative(uint64_t& Hash, const TransformData& T, const Vec3& HeadPosition, const Quat& HeadRot) {
    const Vec3 RelPos = SubVec(T.Position, HeadPosition);
    const Quat Rot = NormalizeQuaternionSafe(T.Rotation);
    const Quat RelRot = QuaternionMultiply(QuaternionInverse(HeadRot), Rot);
    HashShort(Hash, QuantizeSigned(RelPos.X, REL_POS_SCALE));
    HashShort(Hash, QuantizeSigned(RelPos.Y, REL_POS_SCALE));
    HashShort(Hash, QuantizeSigned(RelPos.Z, REL_POS_SCALE));
    HashUInt(Hash, CompressQuaternionSmallestThree(RelRot));
}

// Writes poseSeq, flags, encodingFlags and the pose payload.
void PutPoseBody(std::vector<uint8_t>& Out, const ClientTransformData& Data) {
    const uint8_t Flags = SanitizePoseFlags(Data.Flags);
    PutU16(Out, Data.PoseSeq);
    PutU8(Out, Flags);
    PutU8(Out, ComputeEncodingFlags(Flags));

    const PoseFlagBits B = DecodeFlagBits(Flags);
    const TransformData& Head = Data.Head;
    const Quat HeadRot = NormalizeQuaternionSafe(Head.Rotation);

    if (B.PhysicalValid) {
        if (B.MovingFloorLocal) {
            PutI16(Out, QuantizeSigned(Data.Physical.Position.X, LOCO_POS_SCALE));
            PutI16(Out, QuantizeSigned(Data.Physical.Position.Y, LOCO_POS_SCALE));
            PutI16(Out, QuantizeSigned(Data.Physical.Position.Z, LOCO_POS_SCALE));
            PutI16(Out, QuantizeSigned(QuaternionToYawDegrees(Data.Physical.Rotation), PHYSICAL_YAW_SCALE));
        } else {
            PutI16(Out, QuantizeSigned(Data.XrOriginDeltaPosition.X, LOCO_POS_SCALE));
            PutI16(Out, QuantizeSigned(Data.XrOriginDeltaPosition.Y, LOCO_POS_SCALE));
            PutI16(Out, QuantizeSigned(Data.XrOriginDeltaPosition.Z, LOCO_POS_SCALE));
            PutI16(Out, QuantizeSigned(Data.XrOriginDeltaYaw, PHYSICAL_YAW_SCALE));
        }
    }

    if (B.HeadValid) {
        PutInt24(Out, QuantizeSignedInt24(Head.Position.X, ABS_POS_SCALE));
        PutInt24(Out, QuantizeSignedInt24(Head.Position.Y, ABS_POS_SCALE));
        PutInt24(Out, QuantizeSignedInt24(Head.Position.Z, ABS_POS_SCALE));
        PutU32(Out, CompressQuaternionSmallestThree(HeadRot));
    }

    if (B.RightValid) {
        PutRelative(Out, Data.RightHand, Head.Position, HeadRot);
    }
    if (B.LeftValid) {
        PutRelative(Out, Data.LeftHand, Head.Position, HeadRot);
    }

    size_t VirtualCount = 0;
    if (B.VirtualValid) {
        VirtualCount = (std::min)(Data.Virtuals.size(), static_cast<size_t>(MAX_VIRTUAL_TRANSFORMS));
    }
    PutU8(Out, static_cast<uint8_t>(VirtualCount));
    for (size_t I = 0; I < VirtualCount; ++I) {
        PutRelative(Out, Data.Virtuals[I], Head.Position, HeadRot);
    }
}

// Reads the pose body written by PutPoseBody into C (flags, physical reconstruction, ...).
bool GetPoseBody(Reader& R, ClientTransformData& C, std::string* OutError) {
    C.PoseSeq = R.U16();
    C.Flags = R.U8();
    const uint8_t EncodingFlags = R.U8();

    C.Physical = TransformData();
    C.Head = TransformData();
    C.RightHand = TransformData();
    C.LeftHand = TransformData();
    C.Virtuals.clear();

    const PoseFlagBits B = DecodeFlagBits(C.Flags);

    int16_t DxQ = 0;
    int16_t DyQ = 0;
    int16_t DzQ = 0;
    int16_t DyawQ = 0;
    C.XrOriginDeltaPosition = Vec3();
    C.XrOriginDeltaYaw = 0.0f;
    if (B.PhysicalValid) {
        if (!B.MovingFloorLocal && (EncodingFlags & ENCODING_PHYSICAL_IS_XRORIGIN_DELTA) == 0) {
            return SetError(OutError, "PhysicalValid set but XROrigin delta encoding flag is missing");
        }
        DxQ = R.I16();
        DyQ = R.I16();
        DzQ = R.I16();
        DyawQ = R.I16();
        if (!B.MovingFloorLocal) {
            C.XrOriginDeltaPosition = Vec3(static_cast<float>(DxQ) * LOCO_POS_SCALE,
                                           static_cast<float>(DyQ) * LOCO_POS_SCALE,
                                           static_cast<float>(DzQ) * LOCO_POS_SCALE);
            C.XrOriginDeltaYaw = static_cast<float>(DyawQ) * PHYSICAL_YAW_SCALE;
        }
    }

    Vec3 HeadPos;
    Quat HeadRot;
    if (B.HeadValid) {
        const int32_t Hx = R.I24();
        const int32_t Hy = R.I24();
        const int32_t Hz = R.I24();
        const uint32_t PackedHeadRot = R.U32();
        HeadPos = QuantizedToVec3(Hx, Hy, Hz, ABS_POS_SCALE);
        HeadRot = DecompressQuaternionSmallestThree(PackedHeadRot);
        C.Head.Position = HeadPos;
        C.Head.Rotation = HeadRot;
    }

    if (B.PhysicalValid && B.MovingFloorLocal) {
        C.Physical.Position = Vec3(static_cast<float>(DxQ) * LOCO_POS_SCALE, static_cast<float>(DyQ) * LOCO_POS_SCALE,
                                   static_cast<float>(DzQ) * LOCO_POS_SCALE);
        C.Physical.Rotation = QuaternionFromYawDegrees(static_cast<float>(DyawQ) * PHYSICAL_YAW_SCALE);
    } else if (B.PhysicalValid && B.HeadValid) {
        ReconstructPhysicalPose(HeadPos, HeadRot, C.XrOriginDeltaPosition, C.XrOriginDeltaYaw, C.Physical);
    }

    if (B.RightValid) {
        const int16_t X = R.I16();
        const int16_t Y = R.I16();
        const int16_t Z = R.I16();
        const uint32_t Packed = R.U32();
        const Vec3 RelPos = QuantizedToVec3(X, Y, Z, REL_POS_SCALE);
        const Quat RelRot = DecompressQuaternionSmallestThree(Packed);
        C.RightHand.Position = AddVec(HeadPos, RelPos);
        C.RightHand.Rotation = NormalizeQuaternionSafe(QuaternionMultiply(HeadRot, RelRot));
    }

    if (B.LeftValid) {
        const int16_t X = R.I16();
        const int16_t Y = R.I16();
        const int16_t Z = R.I16();
        const uint32_t Packed = R.U32();
        const Vec3 RelPos = QuantizedToVec3(X, Y, Z, REL_POS_SCALE);
        const Quat RelRot = DecompressQuaternionSmallestThree(Packed);
        C.LeftHand.Position = AddVec(HeadPos, RelPos);
        C.LeftHand.Rotation = NormalizeQuaternionSafe(QuaternionMultiply(HeadRot, RelRot));
    }

    int VirtualCount = R.U8();
    if (VirtualCount > MAX_VIRTUAL_TRANSFORMS) {
        VirtualCount = MAX_VIRTUAL_TRANSFORMS;  // same (misaligning) clamp as C# and Python
    }

    if (VirtualCount > 0 && B.VirtualValid) {
        C.Virtuals.reserve(static_cast<size_t>(VirtualCount));
        for (int J = 0; J < VirtualCount && !R.Failed(); ++J) {
            const int16_t X = R.I16();
            const int16_t Y = R.I16();
            const int16_t Z = R.I16();
            const uint32_t Packed = R.U32();
            const Vec3 RelPos = QuantizedToVec3(X, Y, Z, REL_POS_SCALE);
            const Quat RelRot = DecompressQuaternionSmallestThree(Packed);
            TransformData T;
            T.Position = AddVec(HeadPos, RelPos);
            T.Rotation = NormalizeQuaternionSafe(QuaternionMultiply(HeadRot, RelRot));
            C.Virtuals.push_back(T);
        }
    } else if (VirtualCount > 0) {
        // Flag is unset but payload still has entries: consume them to stay aligned.
        R.Skip(static_cast<size_t>(VirtualCount) * 10u);
    }

    if (R.Failed()) {
        return SetError(OutError, "truncated pose data");
    }
    return true;
}

void PutVariableEntry(std::vector<uint8_t>& Out, const NetworkVariableEntry& V) {
    PutString8(Out, TruncateCodePoints(V.Name, 64));
    PutString16(Out, TruncateCodePoints(V.Value, 1024));
    PutU16(Out, static_cast<uint16_t>(V.LastWriterClientNo));
}

NetworkVariableEntry GetVariableEntry(Reader& R) {
    NetworkVariableEntry V;
    V.Name = R.String8();
    V.Value = R.String16();
    V.LastWriterClientNo = R.U16();
    return V;
}

}  // namespace

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

float DeltaAngle(float Current, float Target) {
    // Mathf.Repeat(t, 360) = Clamp(t - Floor(t / 360) * 360, 0, 360)
    const float T = Target - Current;
    float Delta = ClampFloat(T - std::floor(T / 360.0f) * 360.0f, 0.0f, 360.0f);
    if (Delta > 180.0f) {
        Delta -= 360.0f;
    }
    return Delta;
}

float NormalizeYawDegrees(float Yaw) { return DeltaAngle(0.0f, Yaw); }

Quat NormalizeQuaternionSafe(const Quat& Rotation) {
    const float MagSq = Rotation.X * Rotation.X + Rotation.Y * Rotation.Y + Rotation.Z * Rotation.Z +
                        Rotation.W * Rotation.W;
    if (!std::isfinite(MagSq) || MagSq <= 1e-10f) {
        return Quat();
    }
    const float Mag = std::sqrt(MagSq);
    return Quat(Rotation.X / Mag, Rotation.Y / Mag, Rotation.Z / Mag, Rotation.W / Mag);
}

Quat QuaternionMultiply(const Quat& L, const Quat& R) {
    return Quat(L.W * R.X + L.X * R.W + L.Y * R.Z - L.Z * R.Y, L.W * R.Y + L.Y * R.W + L.Z * R.X - L.X * R.Z,
                L.W * R.Z + L.Z * R.W + L.X * R.Y - L.Y * R.X, L.W * R.W - L.X * R.X - L.Y * R.Y - L.Z * R.Z);
}

Quat QuaternionInverse(const Quat& Rotation) { return Quat(-Rotation.X, -Rotation.Y, -Rotation.Z, Rotation.W); }

Quat QuaternionFromYawDegrees(float YawDegrees) {
    const float Half = YawDegrees * 0.017453292f * 0.5f;
    return Quat(0.0f, std::sin(Half), 0.0f, std::cos(Half));
}

Vec3 RotateVector(const Quat& Q, const Vec3& P) {
    const float Num = Q.X * 2.0f;
    const float Num2 = Q.Y * 2.0f;
    const float Num3 = Q.Z * 2.0f;
    const float Num4 = Q.X * Num;
    const float Num5 = Q.Y * Num2;
    const float Num6 = Q.Z * Num3;
    const float Num7 = Q.X * Num2;
    const float Num8 = Q.X * Num3;
    const float Num9 = Q.Y * Num3;
    const float Num10 = Q.W * Num;
    const float Num11 = Q.W * Num2;
    const float Num12 = Q.W * Num3;
    return Vec3((1.0f - (Num5 + Num6)) * P.X + (Num7 - Num12) * P.Y + (Num8 + Num11) * P.Z,
                (Num7 + Num12) * P.X + (1.0f - (Num4 + Num6)) * P.Y + (Num9 - Num10) * P.Z,
                (Num8 - Num11) * P.X + (Num9 + Num10) * P.Y + (1.0f - (Num4 + Num5)) * P.Z);
}

float QuaternionToYawDegrees(const Quat& Rotation) {
    const Quat Q = NormalizeQuaternionSafe(Rotation);
    const float SinyCosp = 2.0f * (Q.W * Q.Y + Q.Z * Q.X);
    const float CosyCosp = 1.0f - 2.0f * (Q.Y * Q.Y + Q.Z * Q.Z);
    // Mathf.Atan2 is (float)Math.Atan2(double, double).
    const float Radians = static_cast<float>(std::atan2(static_cast<double>(SinyCosp), static_cast<double>(CosyCosp)));
    return NormalizeYawDegrees(Radians * RAD2DEG);
}

uint8_t SanitizePoseFlags(uint8_t Flags) {
    if ((Flags & PoseFlags::HeadValid) == 0) {
        Flags = static_cast<uint8_t>(
            Flags & ~(PoseFlags::RightValid | PoseFlags::LeftValid | PoseFlags::VirtualsValid));
    }
    return Flags;
}

uint8_t ComputeEncodingFlags(uint8_t Flags) {
    uint8_t Encoding = ENCODING_FLAGS_DEFAULT;
    if ((Flags & PoseFlags::MovingFloorLocal) != 0) {
        Encoding = static_cast<uint8_t>(Encoding & ~ENCODING_PHYSICAL_IS_XRORIGIN_DELTA);
    }
    return Encoding;
}

int16_t QuantizeSigned(float Value, float Scale) {
    if (Scale <= 0.0f) {
        return 0;
    }
    const float Scaled = Value / Scale;
    return static_cast<int16_t>(RoundToIntSaturated(Scaled, QUANT_INT16_MIN, QUANT_INT16_MAX));
}

int32_t QuantizeSignedInt24(float Value, float Scale) {
    if (Scale <= 0.0f) {
        return 0;
    }
    return RoundToIntSaturated(Value / Scale, QUANT_INT24_MIN, QUANT_INT24_MAX);
}

uint32_t CompressQuaternionSmallestThree(const Quat& Rotation) {
    const Quat Q = NormalizeQuaternionSafe(Rotation);

    const float Abs[4] = {std::fabs(Q.X), std::fabs(Q.Y), std::fabs(Q.Z), std::fabs(Q.W)};
    int LargestIndex = 0;
    float Largest = Abs[0];
    if (Abs[1] > Largest) {
        LargestIndex = 1;
        Largest = Abs[1];
    }
    if (Abs[2] > Largest) {
        LargestIndex = 2;
        Largest = Abs[2];
    }
    if (Abs[3] > Largest) {
        LargestIndex = 3;
    }

    float Values[4] = {Q.X, Q.Y, Q.Z, Q.W};
    if (Values[LargestIndex] < 0.0f) {
        Values[0] = -Values[0];
        Values[1] = -Values[1];
        Values[2] = -Values[2];
        Values[3] = -Values[3];
    }

    constexpr uint32_t Max10 = 1023;
    uint32_t Packed = static_cast<uint32_t>(LargestIndex) << 30;
    int WriteIndex = 0;
    for (int I = 0; I < 4; ++I) {
        if (I == LargestIndex) {
            continue;
        }
        const float Clamped = ClampFloat(Values[I], QUAT_COMPONENT_MIN, QUAT_COMPONENT_MAX);
        const float Normalized = (Clamped - QUAT_COMPONENT_MIN) / (QUAT_COMPONENT_MAX - QUAT_COMPONENT_MIN);
        const int32_t Rounded = RoundToIntSaturated(Normalized * static_cast<float>(Max10), -2147483647 - 1, 2147483647);
        uint32_t Scaled = static_cast<uint32_t>(Rounded);  // (uint) cast: negative wraps, then clamps like C#
        if (Scaled > Max10) {
            Scaled = Max10;
        }
        const int Shift = 20 - (WriteIndex * 10);
        Packed |= Scaled << Shift;
        ++WriteIndex;
    }
    return Packed;
}

Quat DecompressQuaternionSmallestThree(uint32_t Packed) {
    const int LargestIndex = static_cast<int>((Packed >> 30) & 0x3u);
    const uint32_t Parts[3] = {(Packed >> 20) & 0x3FFu, (Packed >> 10) & 0x3FFu, Packed & 0x3FFu};
    const float Inv = 1.0f / 1023.0f;

    float Values[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    int ReadIndex = 0;
    for (int I = 0; I < 4; ++I) {
        if (I == LargestIndex) {
            continue;
        }
        Values[I] = QUAT_COMPONENT_MIN +
                    ((QUAT_COMPONENT_MAX - QUAT_COMPONENT_MIN) * (static_cast<float>(Parts[ReadIndex]) * Inv));
        ++ReadIndex;
    }

    float SumSquares = 0.0f;
    for (int I = 0; I < 4; ++I) {
        if (I == LargestIndex) {
            continue;
        }
        SumSquares += Values[I] * Values[I];
    }
    const float Rest = 1.0f - SumSquares;
    Values[LargestIndex] = std::sqrt(Rest > 0.0f ? Rest : 0.0f);

    return NormalizeQuaternionSafe(Quat(Values[0], Values[1], Values[2], Values[3]));
}

void ReconstructPhysicalPose(const Vec3& HeadPosition, const Quat& HeadRotation, const Vec3& XrOriginDeltaPosition,
                             float XrOriginDeltaYaw, TransformData& OutPhysical) {
    const Quat DeltaRot = QuaternionFromYawDegrees(XrOriginDeltaYaw);
    const Quat InvDeltaRot = QuaternionInverse(DeltaRot);
    OutPhysical.Position = RotateVector(InvDeltaRot, SubVec(HeadPosition, XrOriginDeltaPosition));
    const float HeadYaw = QuaternionToYawDegrees(HeadRotation);
    const float PhysicalYaw = NormalizeYawDegrees(HeadYaw - XrOriginDeltaYaw);
    OutPhysical.Rotation = QuaternionFromYawDegrees(PhysicalYaw);
}

void ComputeXrOriginDelta(const Vec3& P0, float Yaw0Degrees, const Vec3& P1, float Yaw1Degrees, Vec3& OutT,
                          float& OutDeltaYawDegrees) {
    OutDeltaYawDegrees = DeltaAngle(Yaw0Degrees, Yaw1Degrees);
    const Quat DeltaRotation = QuaternionFromYawDegrees(OutDeltaYawDegrees);
    OutT = SubVec(P1, RotateVector(DeltaRotation, P0));
}

uint64_t ComputePoseSignature(const ClientTransformData& Data) {
    const uint8_t Flags = SanitizePoseFlags(Data.Flags);
    const PoseFlagBits B = DecodeFlagBits(Flags);
    const TransformData& Head = Data.Head;
    const Quat HeadRot = NormalizeQuaternionSafe(Head.Rotation);
    const uint8_t EncodingFlags = ComputeEncodingFlags(Flags);

    uint64_t Hash = 1469598103934665603ULL;  // FNV-1a 64 offset basis
    HashByte(Hash, Flags);
    HashByte(Hash, EncodingFlags);

    if (B.PhysicalValid) {
        if (B.MovingFloorLocal) {
            HashShort(Hash, QuantizeSigned(Data.Physical.Position.X, LOCO_POS_SCALE));
            HashShort(Hash, QuantizeSigned(Data.Physical.Position.Y, LOCO_POS_SCALE));
            HashShort(Hash, QuantizeSigned(Data.Physical.Position.Z, LOCO_POS_SCALE));
            HashShort(Hash, QuantizeSigned(QuaternionToYawDegrees(Data.Physical.Rotation), PHYSICAL_YAW_SCALE));
        } else {
            HashShort(Hash, QuantizeSigned(Data.XrOriginDeltaPosition.X, LOCO_POS_SCALE));
            HashShort(Hash, QuantizeSigned(Data.XrOriginDeltaPosition.Y, LOCO_POS_SCALE));
            HashShort(Hash, QuantizeSigned(Data.XrOriginDeltaPosition.Z, LOCO_POS_SCALE));
            HashShort(Hash, QuantizeSigned(Data.XrOriginDeltaYaw, PHYSICAL_YAW_SCALE));
        }
    }

    if (B.HeadValid) {
        HashInt24(Hash, QuantizeSignedInt24(Head.Position.X, ABS_POS_SCALE));
        HashInt24(Hash, QuantizeSignedInt24(Head.Position.Y, ABS_POS_SCALE));
        HashInt24(Hash, QuantizeSignedInt24(Head.Position.Z, ABS_POS_SCALE));
        HashUInt(Hash, CompressQuaternionSmallestThree(HeadRot));
    }

    if (B.RightValid) {
        HashRelative(Hash, Data.RightHand, Head.Position, HeadRot);
    }
    if (B.LeftValid) {
        HashRelative(Hash, Data.LeftHand, Head.Position, HeadRot);
    }

    size_t VirtualCount = 0;
    if (B.VirtualValid) {
        VirtualCount = (std::min)(Data.Virtuals.size(), static_cast<size_t>(MAX_VIRTUAL_TRANSFORMS));
    }
    HashByte(Hash, static_cast<uint8_t>(VirtualCount));
    for (size_t I = 0; I < VirtualCount; ++I) {
        HashRelative(Hash, Data.Virtuals[I], Head.Position, HeadRot);
    }
    return Hash;
}

namespace {

bool IsDotNetWhitespace(char C) { return C == ' ' || (C >= '\t' && C <= '\r'); }

// int.Parse(string) for the invariant culture: optional surrounding whitespace, optional
// sign, decimal digits, must fit in int32.
bool ParseInt32(const std::string& S, int& Out) {
    size_t I = 0;
    size_t End = S.size();
    while (I < End && IsDotNetWhitespace(S[I])) {
        ++I;
    }
    while (End > I && IsDotNetWhitespace(S[End - 1])) {
        --End;
    }
    bool Negative = false;
    if (I < End && (S[I] == '+' || S[I] == '-')) {
        Negative = S[I] == '-';
        ++I;
    }
    if (I >= End) {
        return false;
    }
    int64_t Value = 0;
    for (; I < End; ++I) {
        if (S[I] < '0' || S[I] > '9') {
            return false;
        }
        Value = Value * 10 + (S[I] - '0');
        if (Value > 2147483648LL) {
            return false;
        }
    }
    if (Negative) {
        Value = -Value;
    }
    if (Value > 2147483647LL || Value < -2147483648LL) {
        return false;
    }
    Out = static_cast<int>(Value);
    return true;
}

}  // namespace

void ParseVersion(const std::string& VersionStr, int& OutMajor, int& OutMinor, int& OutPatch) {
    OutMajor = 0;
    OutMinor = 0;
    OutPatch = 0;
    if (VersionStr.empty() || VersionStr == "unknown") {
        return;
    }

    // Remove any suffix like "-beta" or "+build".
    std::string Base = VersionStr.substr(0, VersionStr.find('-'));
    Base = Base.substr(0, Base.find('+'));

    int Parts[3] = {0, 0, 0};
    size_t Start = 0;
    for (int Index = 0; Index < 3; ++Index) {
        const size_t Dot = Base.find('.', Start);
        const std::string Part = Base.substr(Start, Dot == std::string::npos ? std::string::npos : Dot - Start);
        if (!ParseInt32(Part, Parts[Index])) {
            return;  // invalid input gives (0, 0, 0)
        }
        if (Dot == std::string::npos) {
            break;
        }
        Start = Dot + 1;
    }
    OutMajor = (std::min)(Parts[0], 255);
    OutMinor = (std::min)(Parts[1], 255);
    OutPatch = (std::min)(Parts[2], 255);
}

bool IsVersionCompatible(const std::string& ClientVersion, int ServerMajor, int ServerMinor, int ServerPatch) {
    (void)ServerPatch;  // patch mismatches are always fine
    int ClientMajor = 0;
    int ClientMinor = 0;
    int ClientPatch = 0;
    ParseVersion(ClientVersion, ClientMajor, ClientMinor, ClientPatch);
    if (ClientMajor == 0 && ClientMinor == 0) {
        return true;
    }
    if (ServerMajor == 0 && ServerMinor == 0) {
        return true;
    }
    return ClientMajor == ServerMajor && ClientMinor == ServerMinor;
}

// ---------------------------------------------------------------------------
// Serialization
// ---------------------------------------------------------------------------

void SerializeClientPose(std::vector<uint8_t>& Out, const ClientTransformData& In) {
    PutU8(Out, MSG_CLIENT_POSE);
    PutU8(Out, PROTOCOL_VERSION);
    PutString8Truncated(Out, In.DeviceId);
    PutPoseBody(Out, In);
}

void SerializeClientHello(std::vector<uint8_t>& Out, const std::string& DeviceId, bool IsStealth) {
    PutU8(Out, MSG_CLIENT_HELLO);
    PutU8(Out, PROTOCOL_VERSION);
    PutU8(Out, IsStealth ? CLIENT_HELLO_FLAG_STEALTH : static_cast<uint8_t>(0));
    PutString8Truncated(Out, DeviceId);
}

void SerializeStealthHandshake(std::vector<uint8_t>& Out, const std::string& DeviceId) {
    PutU8(Out, MSG_CLIENT_POSE);
    PutU8(Out, PROTOCOL_VERSION);
    PutString8Truncated(Out, DeviceId);
    PutU16(Out, 0);
    PutU8(Out, PoseFlags::IsStealth);
    PutU8(Out, ENCODING_FLAGS_DEFAULT);
    PutU8(Out, 0);
}

void SerializeObjectPose(std::vector<uint8_t>& Out, const std::string& DeviceId, uint32_t ObjectId, uint16_t PoseSeq,
                         const Vec3& Position, const Quat& Rotation) {
    PutU8(Out, MSG_OBJECT_POSE);
    PutU8(Out, PROTOCOL_VERSION);
    PutString8Truncated(Out, DeviceId);
    PutU32(Out, ObjectId);
    PutU16(Out, PoseSeq);
    PutInt24(Out, QuantizeSignedInt24(Position.X, ABS_POS_SCALE));
    PutInt24(Out, QuantizeSignedInt24(Position.Y, ABS_POS_SCALE));
    PutInt24(Out, QuantizeSignedInt24(Position.Z, ABS_POS_SCALE));
    PutU32(Out, CompressQuaternionSmallestThree(NormalizeQuaternionSafe(Rotation)));
}

void SerializeObjectOwnershipRequest(std::vector<uint8_t>& Out, const std::string& DeviceId, uint8_t OperationType,
                                     uint32_t ObjectId) {
    PutU8(Out, MSG_OBJECT_OWNERSHIP_REQUEST);
    PutU8(Out, PROTOCOL_VERSION);
    PutString8Truncated(Out, DeviceId);
    PutU8(Out, OperationType);
    PutU32(Out, ObjectId);
}

bool SerializeRpcMessage(std::vector<uint8_t>& Out, const RpcMessage& In, std::string* OutError) {
    if (In.DeviceId.size() > 255) {
        return SetError(OutError, "Device ID is too long. Maximum length is 255 bytes.");
    }
    if (In.TargetClientNos.size() > 255) {
        return SetError(OutError, "Target client count is too large. Maximum count is 255.");
    }
    for (size_t I = 0; I < In.TargetClientNos.size(); ++I) {
        if (In.TargetClientNos[I] < 0 || In.TargetClientNos[I] > 65535) {
            return SetError(OutError, "Target client number out of range");
        }
    }
    if (In.FunctionName.size() > 255) {
        return SetError(OutError, "Function name is too long. Maximum length is 255 bytes.");
    }
    if (In.ArgumentsJson.size() > 65535) {
        return SetError(OutError, "Arguments JSON is too long. Maximum length is 65535 bytes.");
    }

    PutU8(Out, MSG_RPC);
    PutU16(Out, static_cast<uint16_t>(In.SenderClientNo));
    PutString8(Out, In.DeviceId);
    PutU8(Out, static_cast<uint8_t>(In.TargetClientNos.size()));
    for (size_t I = 0; I < In.TargetClientNos.size(); ++I) {
        PutU16(Out, static_cast<uint16_t>(In.TargetClientNos[I]));
    }
    PutString8(Out, In.FunctionName);
    PutString16(Out, In.ArgumentsJson);
    return true;
}

void SerializeGlobalVarSet(std::vector<uint8_t>& Out, const GlobalVarSetData& In) {
    PutU8(Out, MSG_GLOBAL_VAR_SET);
    PutU16(Out, In.SenderClientNo);
    PutString8Truncated(Out, In.DeviceId);
    PutString8(Out, TruncateUtf16Units(In.VariableName, 64));
    PutString16(Out, TruncateUtf16Units(In.VariableValue, 1024));
}

void SerializeClientVarSet(std::vector<uint8_t>& Out, const ClientVarSetData& In) {
    PutU8(Out, MSG_CLIENT_VAR_SET);
    PutU16(Out, In.SenderClientNo);
    PutString8Truncated(Out, In.DeviceId);
    PutU16(Out, In.TargetClientNo);
    PutString8(Out, TruncateUtf16Units(In.VariableName, 64));
    PutString16(Out, TruncateUtf16Units(In.VariableValue, 1024));
}

void SerializeClientVarClear(std::vector<uint8_t>& Out, const ClientVarClearData& In) {
    PutU8(Out, MSG_CLIENT_VAR_CLEAR);
    PutU16(Out, In.SenderClientNo);
    PutString8Truncated(Out, In.DeviceId);
}

void SerializeRoomPose(std::vector<uint8_t>& Out, const RoomTransformData& In) {
    PutU8(Out, MSG_ROOM_POSE);
    PutU8(Out, PROTOCOL_VERSION);
    PutString8Truncated(Out, In.RoomId);
    PutF64(Out, In.BroadcastTime);
    PutU16(Out, static_cast<uint16_t>(In.Clients.size()));
    for (size_t I = 0; I < In.Clients.size() && I < 65535; ++I) {
        const ClientTransformData& C = In.Clients[I];
        PutU16(Out, static_cast<uint16_t>(C.ClientNo));
        PutF64(Out, C.PoseTime);
        PutPoseBody(Out, C);
    }
}

void SerializeDeviceIdMapping(std::vector<uint8_t>& Out, const DeviceIdMappingData& In) {
    PutU8(Out, MSG_DEVICE_ID_MAPPING);
    PutU8(Out, static_cast<uint8_t>(In.ServerVersionMajor & 0xFF));
    PutU8(Out, static_cast<uint8_t>(In.ServerVersionMinor & 0xFF));
    PutU8(Out, static_cast<uint8_t>(In.ServerVersionPatch & 0xFF));
    PutU16(Out, static_cast<uint16_t>(In.Mappings.size()));
    for (size_t I = 0; I < In.Mappings.size() && I < 65535; ++I) {
        const DeviceIdMapping& M = In.Mappings[I];
        PutU16(Out, static_cast<uint16_t>(M.ClientNo));
        PutU8(Out, M.IsStealthMode ? static_cast<uint8_t>(0x01) : static_cast<uint8_t>(0x00));
        PutString8Truncated(Out, M.DeviceId);
    }
}

void SerializeGlobalVarSync(std::vector<uint8_t>& Out, const GlobalVarSyncData& In) {
    PutU8(Out, MSG_GLOBAL_VAR_SYNC);
    PutU16(Out, static_cast<uint16_t>(In.Variables.size()));
    for (size_t I = 0; I < In.Variables.size() && I < 65535; ++I) {
        PutVariableEntry(Out, In.Variables[I]);
    }
}

void SerializeClientVarSync(std::vector<uint8_t>& Out, const ClientVarSyncData& In) {
    PutU8(Out, MSG_CLIENT_VAR_SYNC);
    PutU16(Out, static_cast<uint16_t>(In.Clients.size()));
    for (size_t I = 0; I < In.Clients.size() && I < 65535; ++I) {
        const ClientVariables& C = In.Clients[I];
        PutU16(Out, static_cast<uint16_t>(C.ClientNo));
        PutU16(Out, static_cast<uint16_t>(C.Variables.size()));
        for (size_t J = 0; J < C.Variables.size() && J < 65535; ++J) {
            PutVariableEntry(Out, C.Variables[J]);
        }
    }
}

void SerializeRoomObjects(std::vector<uint8_t>& Out, const RoomObjectsData& In) {
    PutU8(Out, MSG_ROOM_OBJECTS);
    PutU8(Out, PROTOCOL_VERSION);
    PutF64(Out, In.BroadcastTime);
    PutU16(Out, static_cast<uint16_t>(In.Objects.size()));
    for (size_t I = 0; I < In.Objects.size() && I < 65535; ++I) {
        const ObjectStateData& O = In.Objects[I];
        PutU32(Out, O.ObjectId);
        PutU16(Out, static_cast<uint16_t>(O.OwnerClientNo));
        PutU16(Out, O.PoseSeq);
        PutF64(Out, O.PoseTime);
        PutInt24(Out, QuantizeSignedInt24(O.Position.X, ABS_POS_SCALE));
        PutInt24(Out, QuantizeSignedInt24(O.Position.Y, ABS_POS_SCALE));
        PutInt24(Out, QuantizeSignedInt24(O.Position.Z, ABS_POS_SCALE));
        PutU32(Out, CompressQuaternionSmallestThree(O.Rotation));
    }
}

void SerializeObjectOwnershipChanged(std::vector<uint8_t>& Out, const OwnershipChangedData& In) {
    PutU8(Out, MSG_OBJECT_OWNERSHIP_CHANGED);
    PutU32(Out, In.ObjectId);
    PutU16(Out, static_cast<uint16_t>(In.NewOwnerClientNo));
    PutU16(Out, static_cast<uint16_t>(In.PreviousOwnerClientNo));
}

void SerializeObjectOwnershipRejected(std::vector<uint8_t>& Out, const OwnershipRejectedData& In) {
    PutU8(Out, MSG_OBJECT_OWNERSHIP_REJECTED);
    PutU32(Out, In.ObjectId);
    PutU16(Out, static_cast<uint16_t>(In.CurrentOwnerClientNo));
    PutU8(Out, In.ReasonCode);
}

// ---------------------------------------------------------------------------
// Deserialization
// ---------------------------------------------------------------------------

bool Deserialize(const uint8_t* Data, size_t Size, DecodedMessage& Out, std::string* OutError) {
    Out = DecodedMessage();
    if (OutError != nullptr) {
        OutError->clear();
    }
    if (Data == nullptr || Size == 0) {
        return SetError(OutError, "empty payload");
    }

    Reader R(Data, Size);
    const uint8_t Type = R.U8();
    Out.MessageType = Type;

    if (Type < MSG_CLIENT_TRANSFORM || Type > MSG_CLIENT_HELLO) {
        return SetError(OutError, "unknown message type");
    }

    switch (Type) {
        case MSG_ROOM_POSE: {
            if (R.U8() != PROTOCOL_VERSION) {
                return SetError(OutError, "unsupported room pose protocol version");
            }
            RoomTransformData& Room = Out.RoomPose;
            Room.RoomId = R.String8();
            Room.BroadcastTime = R.F64();
            const uint16_t ClientCount = R.U16();
            if (R.Failed()) {
                return SetError(OutError, "truncated room pose header");
            }
            for (uint16_t I = 0; I < ClientCount; ++I) {
                ClientTransformData C;
                C.ClientNo = R.U16();
                C.PoseTime = R.F64();
                if (R.Failed() || !GetPoseBody(R, C, OutError)) {
                    if (OutError != nullptr && OutError->empty()) {
                        *OutError = "truncated room pose client";
                    }
                    return false;
                }
                Room.Clients.push_back(C);
            }
            Out.Kind = MessageKind::RoomPose;
            return true;
        }

        case MSG_RPC: {
            RpcMessage& Rpc = Out.Rpc;
            Rpc.SenderClientNo = R.U16();
            Rpc.DeviceId = R.String8();
            const uint8_t TargetCount = R.U8();
            for (uint8_t I = 0; I < TargetCount && !R.Failed(); ++I) {
                Rpc.TargetClientNos.push_back(R.U16());
            }
            Rpc.FunctionName = R.String8();
            Rpc.ArgumentsJson = R.String16();
            if (R.Failed()) {
                return SetError(OutError, "truncated RPC message");
            }
            Out.Kind = MessageKind::Rpc;
            return true;
        }

        case MSG_DEVICE_ID_MAPPING: {
            DeviceIdMappingData& D = Out.DeviceIdMapping;
            D.ServerVersionMajor = R.U8();
            D.ServerVersionMinor = R.U8();
            D.ServerVersionPatch = R.U8();
            const uint16_t Count = R.U16();
            for (uint16_t I = 0; I < Count && !R.Failed(); ++I) {
                DeviceIdMapping M;
                M.ClientNo = R.U16();
                M.IsStealthMode = R.U8() == 0x01;
                M.DeviceId = R.String8();
                D.Mappings.push_back(M);
            }
            if (R.Failed()) {
                return SetError(OutError, "truncated device id mapping");
            }
            Out.Kind = MessageKind::DeviceIdMapping;
            return true;
        }

        case MSG_GLOBAL_VAR_SYNC: {
            const uint16_t Count = R.U16();
            for (uint16_t I = 0; I < Count && !R.Failed(); ++I) {
                Out.GlobalVarSync.Variables.push_back(GetVariableEntry(R));
            }
            if (R.Failed()) {
                return SetError(OutError, "truncated global var sync");
            }
            Out.Kind = MessageKind::GlobalVarSync;
            return true;
        }

        case MSG_CLIENT_VAR_SYNC: {
            const uint16_t ClientCount = R.U16();
            for (uint16_t I = 0; I < ClientCount && !R.Failed(); ++I) {
                ClientVariables C;
                C.ClientNo = R.U16();
                const uint16_t VarCount = R.U16();
                for (uint16_t J = 0; J < VarCount && !R.Failed(); ++J) {
                    C.Variables.push_back(GetVariableEntry(R));
                }
                Out.ClientVarSync.Clients.push_back(C);
            }
            if (R.Failed()) {
                return SetError(OutError, "truncated client var sync");
            }
            Out.Kind = MessageKind::ClientVarSync;
            return true;
        }

        case MSG_ROOM_OBJECTS: {
            if (R.U8() != PROTOCOL_VERSION) {
                return SetError(OutError, "unsupported room objects protocol version");
            }
            RoomObjectsData& Room = Out.RoomObjects;
            Room.BroadcastTime = R.F64();
            const uint16_t Count = R.U16();
            for (uint16_t I = 0; I < Count && !R.Failed(); ++I) {
                ObjectStateData O;
                O.ObjectId = R.U32();
                O.OwnerClientNo = R.U16();
                O.PoseSeq = R.U16();
                O.PoseTime = R.F64();
                const int32_t Px = R.I24();
                const int32_t Py = R.I24();
                const int32_t Pz = R.I24();
                O.Position = QuantizedToVec3(Px, Py, Pz, ABS_POS_SCALE);
                O.Rotation = DecompressQuaternionSmallestThree(R.U32());
                if (!R.Failed()) {
                    Room.Objects.push_back(O);
                }
            }
            if (R.Failed()) {
                return SetError(OutError, "truncated room objects");
            }
            Out.Kind = MessageKind::RoomObjects;
            return true;
        }

        case MSG_OBJECT_OWNERSHIP_CHANGED: {
            OwnershipChangedData& D = Out.OwnershipChanged;
            D.ObjectId = R.U32();
            D.NewOwnerClientNo = R.U16();
            D.PreviousOwnerClientNo = R.U16();
            if (R.Failed()) {
                return SetError(OutError, "truncated ownership changed");
            }
            Out.Kind = MessageKind::ObjectOwnershipChanged;
            return true;
        }

        case MSG_OBJECT_OWNERSHIP_REJECTED: {
            OwnershipRejectedData& D = Out.OwnershipRejected;
            D.ObjectId = R.U32();
            D.CurrentOwnerClientNo = R.U16();
            D.ReasonCode = R.U8();
            if (R.Failed()) {
                return SetError(OutError, "truncated ownership rejected");
            }
            Out.Kind = MessageKind::ObjectOwnershipRejected;
            return true;
        }

        // ---- Client-originated messages (not decoded by the Unity client) ----

        case MSG_CLIENT_POSE: {
            if (R.U8() != PROTOCOL_VERSION) {
                return SetError(OutError, "unsupported client pose protocol version");
            }
            Out.ClientPose.DeviceId = R.String8();
            if (R.Failed() || !GetPoseBody(R, Out.ClientPose, OutError)) {
                if (OutError != nullptr && OutError->empty()) {
                    *OutError = "truncated client pose";
                }
                return false;
            }
            Out.Kind = MessageKind::ClientPose;
            return true;
        }

        case MSG_CLIENT_HELLO: {
            if (R.U8() != PROTOCOL_VERSION) {
                return SetError(OutError, "unsupported client hello protocol version");
            }
            Out.ClientHello.Flags = R.U8();
            Out.ClientHello.IsStealthMode = (Out.ClientHello.Flags & CLIENT_HELLO_FLAG_STEALTH) != 0;
            Out.ClientHello.DeviceId = R.String8();
            if (R.Failed()) {
                return SetError(OutError, "truncated client hello");
            }
            Out.Kind = MessageKind::ClientHello;
            return true;
        }

        case MSG_GLOBAL_VAR_SET: {
            Out.GlobalVarSet.SenderClientNo = R.U16();
            Out.GlobalVarSet.DeviceId = R.String8();
            Out.GlobalVarSet.VariableName = R.String8();
            Out.GlobalVarSet.VariableValue = R.String16();
            if (R.Failed()) {
                return SetError(OutError, "truncated global var set");
            }
            Out.Kind = MessageKind::GlobalVarSet;
            return true;
        }

        case MSG_CLIENT_VAR_SET: {
            Out.ClientVarSet.SenderClientNo = R.U16();
            Out.ClientVarSet.DeviceId = R.String8();
            Out.ClientVarSet.TargetClientNo = R.U16();
            Out.ClientVarSet.VariableName = R.String8();
            Out.ClientVarSet.VariableValue = R.String16();
            if (R.Failed()) {
                return SetError(OutError, "truncated client var set");
            }
            Out.Kind = MessageKind::ClientVarSet;
            return true;
        }

        case MSG_CLIENT_VAR_CLEAR: {
            Out.ClientVarClear.SenderClientNo = R.U16();
            Out.ClientVarClear.DeviceId = R.String8();
            if (R.Failed()) {
                return SetError(OutError, "truncated client var clear");
            }
            Out.Kind = MessageKind::ClientVarClear;
            return true;
        }

        case MSG_OBJECT_POSE: {
            if (R.U8() != PROTOCOL_VERSION) {
                return SetError(OutError, "unsupported object pose protocol version");
            }
            ObjectPoseData& D = Out.ObjectPose;
            D.DeviceId = R.String8();
            D.ObjectId = R.U32();
            D.PoseSeq = R.U16();
            const int32_t Px = R.I24();
            const int32_t Py = R.I24();
            const int32_t Pz = R.I24();
            D.Position = QuantizedToVec3(Px, Py, Pz, ABS_POS_SCALE);
            D.Rotation = DecompressQuaternionSmallestThree(R.U32());
            if (R.Failed()) {
                return SetError(OutError, "truncated object pose");
            }
            Out.Kind = MessageKind::ObjectPose;
            return true;
        }

        case MSG_OBJECT_OWNERSHIP_REQUEST: {
            if (R.U8() != PROTOCOL_VERSION) {
                return SetError(OutError, "unsupported ownership request protocol version");
            }
            ObjectOwnershipRequestData& D = Out.OwnershipRequest;
            D.DeviceId = R.String8();
            D.OperationType = R.U8();
            D.ObjectId = R.U32();
            if (R.Failed()) {
                return SetError(OutError, "truncated ownership request");
            }
            Out.Kind = MessageKind::ObjectOwnershipRequest;
            return true;
        }

        default:
            // Legacy / reserved types (1, 2, 4, 5): the C# decoder returns null data.
            return SetError(OutError, "unsupported message type");
    }
}

}  // namespace Wire
}  // namespace StylyNetSync
