// selftest: C++-only checks of NetSyncWire behaviours that have no Python counterpart
// (C# specific semantics, helper functions, error paths).

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "../../../Plugins/StylyNetSync/Source/StylyNetSync/Private/Core/NetSyncWire.h"

using namespace StylyNetSync::Wire;

namespace {

int Failures = 0;
int Checks = 0;

void Expect(bool Condition, const char* What, int Line) {
    ++Checks;
    if (!Condition) {
        ++Failures;
        std::printf("FAIL line %d: %s\n", Line, What);
    }
}

#define EXPECT(Cond) Expect((Cond), #Cond, __LINE__)

bool Near(float A, float B, float Tol) { return std::fabs(A - B) <= Tol; }

void TestConstants() {
    EXPECT(PROTOCOL_VERSION == 8);
    EXPECT(MSG_CLIENT_POSE == 11 && MSG_ROOM_POSE == 12 && MSG_CLIENT_HELLO == 19);
    EXPECT(MSG_OBJECT_POSE == 13 && MSG_ROOM_OBJECTS == 14 && MSG_OBJECT_OWNERSHIP_REQUEST == 15);
    EXPECT(MSG_OBJECT_OWNERSHIP_CHANGED == 16 && MSG_OBJECT_OWNERSHIP_REJECTED == 17 && MSG_CLIENT_VAR_CLEAR == 18);
    EXPECT(ENCODING_FLAGS_DEFAULT == 0x1F);
    EXPECT(QUANT_INT24_MAX == 8388607 && QUANT_INT24_MIN == -8388608);
    EXPECT(MAX_VIRTUAL_TRANSFORMS == 50);
}

void TestQuantize() {
    EXPECT(QuantizeSigned(1e30f, 0.01f) == 32767);
    EXPECT(QuantizeSigned(-1e30f, 0.01f) == -32768);
    EXPECT(QuantizeSigned(std::nanf(""), 0.01f) == 0);
    EXPECT(QuantizeSigned(5.0f, 0.0f) == 0);
    // Round half to even (Mathf.RoundToInt).
    EXPECT(QuantizeSigned(0.5f, 1.0f) == 0);
    EXPECT(QuantizeSigned(1.5f, 1.0f) == 2);
    EXPECT(QuantizeSigned(2.5f, 1.0f) == 2);
    EXPECT(QuantizeSigned(-0.5f, 1.0f) == 0);
    EXPECT(QuantizeSigned(-1.5f, 1.0f) == -2);
    EXPECT(QuantizeSignedInt24(1e9f, 0.01f) == 8388607);
    EXPECT(QuantizeSignedInt24(-1e9f, 0.01f) == -8388608);
    EXPECT(QuantizeSignedInt24(1.0f, 0.01f) == 100);
}

void TestYaw() {
    EXPECT(DeltaAngle(0.0f, 180.0f) == 180.0f);
    EXPECT(DeltaAngle(0.0f, -180.0f) == 180.0f);  // Unity returns +180 for +-180
    EXPECT(Near(DeltaAngle(0.0f, 190.0f), -170.0f, 1e-4f));
    EXPECT(Near(DeltaAngle(10.0f, 350.0f), -20.0f, 1e-4f));
    EXPECT(Near(NormalizeYawDegrees(720.0f + 30.0f), 30.0f, 1e-3f));
    EXPECT(Near(QuaternionToYawDegrees(QuaternionFromYawDegrees(90.0f)), 90.0f, 1e-3f));
    EXPECT(Near(QuaternionToYawDegrees(QuaternionFromYawDegrees(-45.0f)), -45.0f, 1e-3f));
    EXPECT(QuaternionToYawDegrees(Quat(0, 0, 0, 0)) == 0.0f);
}

void TestQuaternionCodec() {
    const Quat Identity;
    const uint32_t PackedIdentity = CompressQuaternionSmallestThree(Identity);
    EXPECT(CompressQuaternionSmallestThree(Quat(0, 0, 0, 0)) == PackedIdentity);
    EXPECT(CompressQuaternionSmallestThree(Quat(std::nanf(""), 0, 0, 1)) == PackedIdentity);
    EXPECT(CompressQuaternionSmallestThree(Quat(0, 0, 0, 2.0f)) == PackedIdentity);  // normalized first
    const Quat Back = DecompressQuaternionSmallestThree(PackedIdentity);
    EXPECT(Near(Back.W, 1.0f, 1e-3f) && Near(Back.X, 0.0f, 1e-3f));
    // q and -q map to the same code (largest component made positive).
    EXPECT(CompressQuaternionSmallestThree(Quat(0.1f, 0.2f, 0.3f, 0.9f)) ==
           CompressQuaternionSmallestThree(Quat(-0.1f, -0.2f, -0.3f, -0.9f)));
}

void TestPhysicalReconstruction() {
    // Head at (3, 1.6, 4), XROrigin moved by (1, 0, 2) and rotated by 90 deg.
    const Vec3 HeadPos(3.0f, 1.6f, 4.0f);
    const Quat HeadRot = QuaternionFromYawDegrees(120.0f);
    TransformData Physical;
    ReconstructPhysicalPose(HeadPos, HeadRot, Vec3(1.0f, 0.0f, 2.0f), 90.0f, Physical);
    // physical = Inverse(Euler(0,90,0)) * (head - delta) = Rot(-90) * (2, 1.6, 2)
    EXPECT(Near(Physical.Position.Y, 1.6f, 1e-4f));
    EXPECT(Near(Physical.Position.X * Physical.Position.X + Physical.Position.Z * Physical.Position.Z, 8.0f, 1e-3f));
    EXPECT(Near(QuaternionToYawDegrees(Physical.Rotation), 30.0f, 1e-2f));

    Vec3 T;
    float DYaw = 0.0f;
    ComputeXrOriginDelta(Vec3(0, 0, 0), 0.0f, Vec3(5, 0, 6), 270.0f, T, DYaw);
    EXPECT(Near(DYaw, -90.0f, 1e-3f) && Near(T.X, 5.0f, 1e-4f) && Near(T.Z, 6.0f, 1e-4f));
}

void TestVersion() {
    int A = -1;
    int B = -1;
    int C = -1;
    ParseVersion("0.7.5", A, B, C);
    EXPECT(A == 0 && B == 7 && C == 5);
    ParseVersion("1.2.3-beta", A, B, C);
    EXPECT(A == 1 && B == 2 && C == 3);
    ParseVersion("1.2.3+build.5", A, B, C);
    EXPECT(A == 1 && B == 2 && C == 3);
    ParseVersion("1.2", A, B, C);
    EXPECT(A == 1 && B == 2 && C == 0);
    ParseVersion("7", A, B, C);
    EXPECT(A == 7 && B == 0 && C == 0);
    ParseVersion("300.999.4", A, B, C);
    EXPECT(A == 255 && B == 255 && C == 4);
    ParseVersion(" 1 . 2 . 3 ", A, B, C);
    EXPECT(A == 1 && B == 2 && C == 3);
    ParseVersion("unknown", A, B, C);
    EXPECT(A == 0 && B == 0 && C == 0);
    ParseVersion("", A, B, C);
    EXPECT(A == 0 && B == 0 && C == 0);
    ParseVersion("abc.1.2", A, B, C);
    EXPECT(A == 0 && B == 0 && C == 0);
    ParseVersion("1..3", A, B, C);
    EXPECT(A == 0 && B == 0 && C == 0);
    ParseVersion("99999999999.1.1", A, B, C);
    EXPECT(A == 0 && B == 0 && C == 0);
    ParseVersion("-1.2.3", A, B, C);
    EXPECT(A == 0 && B == 0 && C == 0);

    EXPECT(IsVersionCompatible("0.17.5", 0, 17, 0));
    EXPECT(IsVersionCompatible("0.17.5", 0, 17, 99));
    EXPECT(!IsVersionCompatible("0.17.5", 0, 16, 5));
    EXPECT(!IsVersionCompatible("1.17.5", 0, 17, 5));
    EXPECT(IsVersionCompatible("unknown", 5, 5, 5));
    EXPECT(IsVersionCompatible("0.0.1", 5, 5, 5));
    EXPECT(IsVersionCompatible("1.2.3", 0, 0, 7));
}

std::string Utf8Repeat(const char* Unit, int Count) {
    std::string S;
    for (int I = 0; I < Count; ++I) {
        S += Unit;
    }
    return S;
}

void TestVariableTruncation() {
    // C# truncates by UTF-16 code units: 40 emoji (2 units each) -> 32 emoji = 128 bytes.
    GlobalVarSetData G;
    G.VariableName = Utf8Repeat("\xF0\x9F\x98\x80", 40);
    G.VariableValue = "v";
    std::vector<uint8_t> Out;
    SerializeGlobalVarSet(Out, G);
    // type(1) + sender(2) + devLen(1) + nameLen(1) + name + valueLen(2) + value
    EXPECT(Out.size() == 1 + 2 + 1 + 1 + 128 + 2 + 1);
    EXPECT(Out[4] == 128);

    // 63 ASCII + one emoji: the emoji is cut in half -> lone surrogate -> U+FFFD (EF BF BD).
    G.VariableName = std::string(63, 'a') + "\xF0\x9F\x98\x80";
    Out.clear();
    SerializeGlobalVarSet(Out, G);
    EXPECT(Out[4] == 63 + 3);
    EXPECT(Out[4 + 1 + 63] == 0xEF && Out[4 + 1 + 64] == 0xBF && Out[4 + 1 + 65] == 0xBD);

    // Value: 1024 units.
    G.VariableName = "n";
    G.VariableValue = std::string(3000, 'x');
    Out.clear();
    SerializeGlobalVarSet(Out, G);
    EXPECT(Out.size() == 1 + 2 + 1 + 1 + 1 + 2 + 1024);

    // Device id is cut at 255 bytes.
    ClientVarClearData Clear;
    Clear.DeviceId = std::string(400, 'd');
    Out.clear();
    SerializeClientVarClear(Out, Clear);
    EXPECT(Out.size() == 1 + 2 + 1 + 255 && Out[3] == 255);
}

void TestRpcErrors() {
    RpcMessage M;
    M.FunctionName = "f";
    std::vector<uint8_t> Out = {0xAA};
    std::string Err;
    EXPECT(SerializeRpcMessage(Out, M, &Err) && Out.size() > 1 && Out[0] == 0xAA);

    auto ExpectRejected = [&](const RpcMessage& Bad, int Line) {
        std::vector<uint8_t> Buffer = {1, 2, 3};
        std::string Error;
        Expect(!SerializeRpcMessage(Buffer, Bad, &Error) && Buffer.size() == 3 && !Error.empty(), "rpc rejected", Line);
    };
    RpcMessage Bad = M;
    Bad.DeviceId = std::string(256, 'a');
    ExpectRejected(Bad, __LINE__);
    Bad = M;
    Bad.FunctionName = std::string(256, 'a');
    ExpectRejected(Bad, __LINE__);
    Bad = M;
    Bad.TargetClientNos.assign(256, 1);
    ExpectRejected(Bad, __LINE__);
    Bad = M;
    Bad.TargetClientNos = {1, 65536};
    ExpectRejected(Bad, __LINE__);
    Bad = M;
    Bad.TargetClientNos = {-1};
    ExpectRejected(Bad, __LINE__);
    Bad = M;
    Bad.ArgumentsJson = std::string(65536, 'j');
    ExpectRejected(Bad, __LINE__);

    // Limits themselves are accepted.
    RpcMessage Edge = M;
    Edge.DeviceId = std::string(255, 'a');
    Edge.FunctionName = std::string(255, 'f');
    Edge.TargetClientNos.assign(255, 65535);
    Edge.ArgumentsJson = std::string(65535, 'j');
    Out.clear();
    EXPECT(SerializeRpcMessage(Out, Edge));
    DecodedMessage D;
    EXPECT(Deserialize(Out.data(), Out.size(), D) && D.Kind == MessageKind::Rpc);
    EXPECT(D.Rpc.TargetClientNos.size() == 255 && D.Rpc.ArgumentsJson.size() == 65535);
}

void TestDecoderRejections() {
    DecodedMessage D;
    std::string Err;
    EXPECT(!Deserialize(nullptr, 0, D, &Err) && !Err.empty());
    const uint8_t Zero[1] = {0};
    EXPECT(!Deserialize(Zero, 1, D) && D.MessageType == 0 && D.Kind == MessageKind::Invalid);
    const uint8_t TooBig[4] = {20, 8, 0, 0};
    EXPECT(!Deserialize(TooBig, 4, D) && D.MessageType == 20);
    const uint8_t Legacy[4] = {MSG_ROOM_TRANSFORM, 8, 0, 0};
    EXPECT(!Deserialize(Legacy, 4, D) && D.MessageType == MSG_ROOM_TRANSFORM);

    // Protocol version mismatch (C# throws).
    std::vector<uint8_t> Out;
    RoomTransformData Room;
    Room.RoomId = "r";
    SerializeRoomPose(Out, Room);
    EXPECT(Deserialize(Out.data(), Out.size(), D) && D.Kind == MessageKind::RoomPose && D.RoomPose.RoomId == "r");
    Out[1] = 7;
    EXPECT(!Deserialize(Out.data(), Out.size(), D, &Err) && Err.find("version") != std::string::npos);

    // PhysicalValid without the XROrigin-delta encoding flag (and no MovingFloorLocal) is rejected.
    ClientTransformData C;
    C.Flags = PoseFlags::PhysicalValid | PoseFlags::HeadValid;
    RoomTransformData R2;
    R2.Clients.push_back(C);
    Out.clear();
    SerializeRoomPose(Out, R2);
    EXPECT(Deserialize(Out.data(), Out.size(), D));
    // flags byte of client 0: type(1) ver(1) roomLen(1) bt(8) count(2) clientNo(2) poseTime(8) seq(2) -> 25
    EXPECT(Out[25] == (PoseFlags::PhysicalValid | PoseFlags::HeadValid));
    Out[26] = ENCODING_FLAGS_DEFAULT & static_cast<uint8_t>(~ENCODING_PHYSICAL_IS_XRORIGIN_DELTA);
    EXPECT(!Deserialize(Out.data(), Out.size(), D, &Err) && Err.find("XROrigin") != std::string::npos);
}

void TestPoseRoundTripAndSignature() {
    ClientTransformData C;
    C.DeviceId = "device-1";
    C.PoseSeq = 77;
    C.Flags = PoseFlags::PhysicalValid | PoseFlags::HeadValid | PoseFlags::RightValid | PoseFlags::LeftValid |
              PoseFlags::VirtualsValid;
    C.XrOriginDeltaPosition = Vec3(1.0f, 0.0f, -2.0f);
    C.XrOriginDeltaYaw = 33.0f;
    C.Head.Position = Vec3(1.0f, 1.7f, 2.0f);
    C.Head.Rotation = QuaternionFromYawDegrees(40.0f);
    C.RightHand.Position = Vec3(1.3f, 1.4f, 2.3f);
    C.LeftHand.Position = Vec3(0.7f, 1.4f, 2.3f);
    TransformData V;
    V.Position = Vec3(1.0f, 1.0f, 2.5f);
    C.Virtuals.push_back(V);

    std::vector<uint8_t> Out;
    SerializeClientPose(Out, C);
    DecodedMessage D;
    EXPECT(Deserialize(Out.data(), Out.size(), D) && D.Kind == MessageKind::ClientPose);
    EXPECT(D.ClientPose.DeviceId == "device-1" && D.ClientPose.PoseSeq == 77);
    EXPECT(Near(D.ClientPose.Head.Position.Y, 1.7f, 0.006f));
    EXPECT(Near(D.ClientPose.RightHand.Position.X, 1.3f, 0.01f));
    EXPECT(D.ClientPose.Virtuals.size() == 1 && Near(D.ClientPose.Virtuals[0].Position.Z, 2.5f, 0.01f));
    EXPECT(Near(D.ClientPose.XrOriginDeltaYaw, 33.0f, 0.06f));

    // Signature ignores pose sequence and device id, reacts to content.
    const uint64_t Sig = ComputePoseSignature(C);
    ClientTransformData C2 = C;
    C2.PoseSeq = 5;
    C2.DeviceId = "other";
    EXPECT(ComputePoseSignature(C2) == Sig);
    C2.Head.Position.X += 0.02f;
    EXPECT(ComputePoseSignature(C2) != Sig);
    C2 = C;
    C2.Virtuals.clear();
    EXPECT(ComputePoseSignature(C2) != Sig);

    // Sub-quantum changes keep the signature (this is what suppresses redundant sends).
    C2 = C;
    C2.Head.Position.X += 0.0005f;
    EXPECT(ComputePoseSignature(C2) == Sig);

    // Virtuals beyond 50 are ignored, and relative parts without HeadValid are sanitized away.
    C2 = C;
    for (int I = 0; I < 80; ++I) {
        C2.Virtuals.push_back(V);
    }
    Out.clear();
    SerializeClientPose(Out, C2);
    EXPECT(Deserialize(Out.data(), Out.size(), D) && D.ClientPose.Virtuals.size() == 50);
    C2 = C;
    C2.Flags = PoseFlags::RightValid | PoseFlags::LeftValid | PoseFlags::VirtualsValid;
    EXPECT(SanitizePoseFlags(C2.Flags) == 0);
    Out.clear();
    SerializeClientPose(Out, C2);
    // type, ver, devLen, "device-1"(8), seq(2), flags, enc, virtualCount
    EXPECT(Out.size() == 1 + 1 + 1 + 8 + 2 + 1 + 1 + 1);
}

void TestStealthAndHello() {
    std::vector<uint8_t> Out;
    SerializeStealthHandshake(Out, "abc");
    DecodedMessage D;
    EXPECT(Deserialize(Out.data(), Out.size(), D) && D.Kind == MessageKind::ClientPose);
    EXPECT(D.ClientPose.Flags == PoseFlags::IsStealth && D.ClientPose.DeviceId == "abc");

    Out.clear();
    SerializeClientHello(Out, "abc", true);
    EXPECT(Deserialize(Out.data(), Out.size(), D) && D.Kind == MessageKind::ClientHello);
    EXPECT(D.ClientHello.IsStealthMode && D.ClientHello.DeviceId == "abc");
    EXPECT(Out[2] == CLIENT_HELLO_FLAG_STEALTH);
}

void TestVirtualOverflowClamp() {
    // A (malformed) room pose announcing 60 virtuals: like C#/Python the decoder reads only 50.
    ClientTransformData C;
    C.Flags = PoseFlags::HeadValid | PoseFlags::VirtualsValid;
    RoomTransformData Room;
    Room.Clients.push_back(C);
    std::vector<uint8_t> Out;
    SerializeRoomPose(Out, Room);
    // The virtual count byte is the last byte; raise it to 60 and append 60 entries.
    Out.back() = 60;
    for (int I = 0; I < 60 * 10; ++I) {
        Out.push_back(0);
    }
    DecodedMessage D;
    EXPECT(Deserialize(Out.data(), Out.size(), D) && D.RoomPose.Clients[0].Virtuals.size() == 50);
}

}  // namespace

int main() {
    TestConstants();
    TestQuantize();
    TestYaw();
    TestQuaternionCodec();
    TestPhysicalReconstruction();
    TestVersion();
    TestVariableTruncation();
    TestRpcErrors();
    TestDecoderRejections();
    TestPoseRoundTripAndSignature();
    TestStealthAndHello();
    TestVirtualOverflowClamp();
    std::printf("selftest: %d checks, %d failures\n", Checks, Failures);
    return Failures == 0 ? 0 : 1;
}
