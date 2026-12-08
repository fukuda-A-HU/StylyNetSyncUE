// wire_tool: command line harness around StylyNetSync::Wire used by run_wire_tests.py.
//
//   wire_tool encode <cases.txt>             one "<id> <hex>" line per case (C++ encoder output)
//   wire_tool decode <messages.txt>          one "<id> OK|FAIL <tokens>" line per "<id> <hex>" input
//   wire_tool fuzz <messages.txt> <seed> <n> truncation / mutation / garbage robustness check
//
// Text format: whitespace separated tokens. float32 = 8 hex digits (IEEE bits), float64 = 16 hex
// digits, strings = hex of the UTF-8 bytes ("-" for empty), integers = decimal.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include "../../../Plugins/StylyNetSync/Source/StylyNetSync/Private/Core/NetSyncWire.h"

using namespace StylyNetSync::Wire;

namespace {

// ---------------------------------------------------------------------------
// Token reader / writer
// ---------------------------------------------------------------------------

class Tokens {
public:
    explicit Tokens(const std::string& Line) {
        std::istringstream Stream(Line);
        std::string Token;
        while (Stream >> Token) {
            Items.push_back(Token);
        }
    }

    bool Ok() const { return !bBad; }

    std::string Next() {
        if (Index >= Items.size()) {
            bBad = true;
            return std::string();
        }
        return Items[Index++];
    }

    int64_t Int() {
        const std::string T = Next();
        return std::strtoll(T.c_str(), nullptr, 10);
    }

    uint32_t HexU32() { return static_cast<uint32_t>(std::strtoull(Next().c_str(), nullptr, 16)); }

    float F32() {
        const uint32_t Bits = HexU32();
        float V = 0.0f;
        std::memcpy(&V, &Bits, sizeof(V));
        return V;
    }

    double F64() {
        const uint64_t Bits = std::strtoull(Next().c_str(), nullptr, 16);
        double V = 0.0;
        std::memcpy(&V, &Bits, sizeof(V));
        return V;
    }

    std::string Str() {
        const std::string T = Next();
        std::string Result;
        if (T == "-") {
            return Result;
        }
        for (size_t I = 0; I + 1 < T.size(); I += 2) {
            Result.push_back(static_cast<char>(std::strtoul(T.substr(I, 2).c_str(), nullptr, 16)));
        }
        return Result;
    }

    Vec3 ReadVec3() {
        Vec3 V;
        V.X = F32();
        V.Y = F32();
        V.Z = F32();
        return V;
    }

    Quat ReadQuat() {
        Quat Q;
        Q.X = F32();
        Q.Y = F32();
        Q.Z = F32();
        Q.W = F32();
        return Q;
    }

    TransformData ReadTransform() {
        TransformData T;
        T.Position = ReadVec3();
        T.Rotation = ReadQuat();
        return T;
    }

private:
    std::vector<std::string> Items;
    size_t Index = 0;
    bool bBad = false;
};

std::string Hex(const uint8_t* Data, size_t Size) {
    static const char* Digits = "0123456789abcdef";
    std::string S;
    for (size_t I = 0; I < Size; ++I) {
        S.push_back(Digits[Data[I] >> 4]);
        S.push_back(Digits[Data[I] & 0xF]);
    }
    return S;
}

std::string HexStr(const std::string& S) {
    if (S.empty()) {
        return "-";
    }
    return Hex(reinterpret_cast<const uint8_t*>(S.data()), S.size());
}

bool FromHex(const std::string& S, std::vector<uint8_t>& Out) {
    Out.clear();
    if (S == "-") {
        return true;
    }
    if (S.size() % 2 != 0) {
        return false;
    }
    for (size_t I = 0; I < S.size(); I += 2) {
        Out.push_back(static_cast<uint8_t>(std::strtoul(S.substr(I, 2).c_str(), nullptr, 16)));
    }
    return true;
}

class Dump {
public:
    void Word(const std::string& W) {
        Text += ' ';
        Text += W;
    }
    void I(int64_t V) { Word(std::to_string(V)); }
    void F(float V) {
        uint32_t Bits = 0;
        std::memcpy(&Bits, &V, sizeof(Bits));
        char Buf[16];
        std::snprintf(Buf, sizeof(Buf), "%08x", static_cast<unsigned>(Bits));
        Word(Buf);
    }
    void D(double V) {
        uint64_t Bits = 0;
        std::memcpy(&Bits, &V, sizeof(Bits));
        char Buf[32];
        std::snprintf(Buf, sizeof(Buf), "%016llx", static_cast<unsigned long long>(Bits));
        Word(Buf);
    }
    void S(const std::string& V) { Word(HexStr(V)); }
    void V3(const Vec3& V) {
        F(V.X);
        F(V.Y);
        F(V.Z);
    }
    void Q(const Quat& V) {
        F(V.X);
        F(V.Y);
        F(V.Z);
        F(V.W);
    }
    void T(const TransformData& V) {
        V3(V.Position);
        Q(V.Rotation);
    }

    std::string Text;
};

// ---------------------------------------------------------------------------
// Case parsing (Python writes these, C++ encodes them)
// ---------------------------------------------------------------------------

void ReadPose(Tokens& T, ClientTransformData& C) {
    C.PoseSeq = static_cast<uint16_t>(T.Int());
    C.Flags = static_cast<uint8_t>(T.Int());
    C.XrOriginDeltaPosition = T.ReadVec3();
    C.XrOriginDeltaYaw = T.F32();
    C.Physical = T.ReadTransform();
    C.Head = T.ReadTransform();
    C.RightHand = T.ReadTransform();
    C.LeftHand = T.ReadTransform();
    const int64_t Count = T.Int();
    for (int64_t I = 0; I < Count && T.Ok(); ++I) {
        C.Virtuals.push_back(T.ReadTransform());
    }
}

NetworkVariableEntry ReadEntry(Tokens& T) {
    NetworkVariableEntry E;
    E.Name = T.Str();
    E.Value = T.Str();
    E.LastWriterClientNo = static_cast<int>(T.Int());
    return E;
}

bool EncodeCase(const std::string& Line, std::string& OutId, std::vector<uint8_t>& Bytes) {
    Tokens T(Line);
    const std::string Kind = T.Next();
    OutId = T.Next();
    Bytes.clear();

    if (Kind == "CLIENT_POSE") {
        ClientTransformData C;
        C.DeviceId = T.Str();
        ReadPose(T, C);
        SerializeClientPose(Bytes, C);
    } else if (Kind == "ROOM_POSE") {
        RoomTransformData Room;
        Room.RoomId = T.Str();
        Room.BroadcastTime = T.F64();
        const int64_t N = T.Int();
        for (int64_t I = 0; I < N && T.Ok(); ++I) {
            ClientTransformData C;
            C.ClientNo = static_cast<int>(T.Int());
            C.PoseTime = T.F64();
            ReadPose(T, C);
            Room.Clients.push_back(C);
        }
        SerializeRoomPose(Bytes, Room);
    } else if (Kind == "HELLO") {
        const std::string Dev = T.Str();
        SerializeClientHello(Bytes, Dev, T.Int() != 0);
    } else if (Kind == "STEALTH") {
        SerializeStealthHandshake(Bytes, T.Str());
    } else if (Kind == "OBJECT_POSE") {
        const std::string Dev = T.Str();
        const uint32_t ObjectId = static_cast<uint32_t>(T.Int());
        const uint16_t Seq = static_cast<uint16_t>(T.Int());
        const Vec3 P = T.ReadVec3();
        const Quat Q = T.ReadQuat();
        SerializeObjectPose(Bytes, Dev, ObjectId, Seq, P, Q);
    } else if (Kind == "OWN_REQ") {
        const std::string Dev = T.Str();
        const uint8_t Op = static_cast<uint8_t>(T.Int());
        SerializeObjectOwnershipRequest(Bytes, Dev, Op, static_cast<uint32_t>(T.Int()));
    } else if (Kind == "RPC") {
        RpcMessage M;
        M.SenderClientNo = static_cast<int>(T.Int());
        M.DeviceId = T.Str();
        const int64_t N = T.Int();
        for (int64_t I = 0; I < N && T.Ok(); ++I) {
            M.TargetClientNos.push_back(static_cast<int>(T.Int()));
        }
        M.FunctionName = T.Str();
        M.ArgumentsJson = T.Str();
        if (!SerializeRpcMessage(Bytes, M)) {
            return false;
        }
    } else if (Kind == "GVAR_SET") {
        GlobalVarSetData D;
        D.SenderClientNo = static_cast<uint16_t>(T.Int());
        D.DeviceId = T.Str();
        D.VariableName = T.Str();
        D.VariableValue = T.Str();
        SerializeGlobalVarSet(Bytes, D);
    } else if (Kind == "CVAR_SET") {
        ClientVarSetData D;
        D.SenderClientNo = static_cast<uint16_t>(T.Int());
        D.DeviceId = T.Str();
        D.TargetClientNo = static_cast<uint16_t>(T.Int());
        D.VariableName = T.Str();
        D.VariableValue = T.Str();
        SerializeClientVarSet(Bytes, D);
    } else if (Kind == "CVAR_CLEAR") {
        ClientVarClearData D;
        D.SenderClientNo = static_cast<uint16_t>(T.Int());
        D.DeviceId = T.Str();
        SerializeClientVarClear(Bytes, D);
    } else if (Kind == "DEVMAP") {
        DeviceIdMappingData D;
        D.ServerVersionMajor = static_cast<int>(T.Int());
        D.ServerVersionMinor = static_cast<int>(T.Int());
        D.ServerVersionPatch = static_cast<int>(T.Int());
        const int64_t N = T.Int();
        for (int64_t I = 0; I < N && T.Ok(); ++I) {
            DeviceIdMapping M;
            M.ClientNo = static_cast<int>(T.Int());
            M.IsStealthMode = T.Int() != 0;
            M.DeviceId = T.Str();
            D.Mappings.push_back(M);
        }
        SerializeDeviceIdMapping(Bytes, D);
    } else if (Kind == "GVAR_SYNC") {
        GlobalVarSyncData D;
        const int64_t N = T.Int();
        for (int64_t I = 0; I < N && T.Ok(); ++I) {
            D.Variables.push_back(ReadEntry(T));
        }
        SerializeGlobalVarSync(Bytes, D);
    } else if (Kind == "CVAR_SYNC") {
        ClientVarSyncData D;
        const int64_t N = T.Int();
        for (int64_t I = 0; I < N && T.Ok(); ++I) {
            ClientVariables C;
            C.ClientNo = static_cast<int>(T.Int());
            const int64_t M = T.Int();
            for (int64_t J = 0; J < M && T.Ok(); ++J) {
                C.Variables.push_back(ReadEntry(T));
            }
            D.Clients.push_back(C);
        }
        SerializeClientVarSync(Bytes, D);
    } else if (Kind == "ROOM_OBJECTS") {
        RoomObjectsData D;
        D.BroadcastTime = T.F64();
        const int64_t N = T.Int();
        for (int64_t I = 0; I < N && T.Ok(); ++I) {
            ObjectStateData O;
            O.ObjectId = static_cast<uint32_t>(T.Int());
            O.OwnerClientNo = static_cast<int>(T.Int());
            O.PoseSeq = static_cast<uint16_t>(T.Int());
            O.PoseTime = T.F64();
            O.Position = T.ReadVec3();
            O.Rotation = T.ReadQuat();
            D.Objects.push_back(O);
        }
        SerializeRoomObjects(Bytes, D);
    } else if (Kind == "OWN_CHANGED") {
        OwnershipChangedData D;
        D.ObjectId = static_cast<uint32_t>(T.Int());
        D.NewOwnerClientNo = static_cast<int>(T.Int());
        D.PreviousOwnerClientNo = static_cast<int>(T.Int());
        SerializeObjectOwnershipChanged(Bytes, D);
    } else if (Kind == "OWN_REJECTED") {
        OwnershipRejectedData D;
        D.ObjectId = static_cast<uint32_t>(T.Int());
        D.CurrentOwnerClientNo = static_cast<int>(T.Int());
        D.ReasonCode = static_cast<uint8_t>(T.Int());
        SerializeObjectOwnershipRejected(Bytes, D);
    } else {
        return false;
    }
    return T.Ok();
}

// ---------------------------------------------------------------------------
// Decode dump (schema mirrored by run_wire_tests.py)
// ---------------------------------------------------------------------------

void DumpPose(Dump& D, const ClientTransformData& C) {
    D.I(C.PoseSeq);
    D.I(C.Flags);
    D.V3(C.XrOriginDeltaPosition);
    D.F(C.XrOriginDeltaYaw);
    D.T(C.Physical);
    D.T(C.Head);
    D.T(C.RightHand);
    D.T(C.LeftHand);
    D.I(static_cast<int64_t>(C.Virtuals.size()));
    for (size_t I = 0; I < C.Virtuals.size(); ++I) {
        D.T(C.Virtuals[I]);
    }
}

void DumpEntry(Dump& D, const NetworkVariableEntry& E) {
    D.S(E.Name);
    D.S(E.Value);
    D.I(E.LastWriterClientNo);
}

std::string DumpMessage(const DecodedMessage& M) {
    Dump D;
    switch (M.Kind) {
        case MessageKind::RoomPose:
            D.S(M.RoomPose.RoomId);
            D.D(M.RoomPose.BroadcastTime);
            D.I(static_cast<int64_t>(M.RoomPose.Clients.size()));
            for (size_t I = 0; I < M.RoomPose.Clients.size(); ++I) {
                const ClientTransformData& C = M.RoomPose.Clients[I];
                D.I(C.ClientNo);
                D.D(C.PoseTime);
                DumpPose(D, C);
            }
            break;
        case MessageKind::ClientPose:
            D.S(M.ClientPose.DeviceId);
            DumpPose(D, M.ClientPose);
            break;
        case MessageKind::Rpc:
            D.I(M.Rpc.SenderClientNo);
            D.S(M.Rpc.DeviceId);
            D.I(static_cast<int64_t>(M.Rpc.TargetClientNos.size()));
            for (size_t I = 0; I < M.Rpc.TargetClientNos.size(); ++I) {
                D.I(M.Rpc.TargetClientNos[I]);
            }
            D.S(M.Rpc.FunctionName);
            D.S(M.Rpc.ArgumentsJson);
            break;
        case MessageKind::DeviceIdMapping:
            D.I(M.DeviceIdMapping.ServerVersionMajor);
            D.I(M.DeviceIdMapping.ServerVersionMinor);
            D.I(M.DeviceIdMapping.ServerVersionPatch);
            D.I(static_cast<int64_t>(M.DeviceIdMapping.Mappings.size()));
            for (size_t I = 0; I < M.DeviceIdMapping.Mappings.size(); ++I) {
                const DeviceIdMapping& X = M.DeviceIdMapping.Mappings[I];
                D.I(X.ClientNo);
                D.I(X.IsStealthMode ? 1 : 0);
                D.S(X.DeviceId);
            }
            break;
        case MessageKind::GlobalVarSync:
            D.I(static_cast<int64_t>(M.GlobalVarSync.Variables.size()));
            for (size_t I = 0; I < M.GlobalVarSync.Variables.size(); ++I) {
                DumpEntry(D, M.GlobalVarSync.Variables[I]);
            }
            break;
        case MessageKind::ClientVarSync:
            D.I(static_cast<int64_t>(M.ClientVarSync.Clients.size()));
            for (size_t I = 0; I < M.ClientVarSync.Clients.size(); ++I) {
                const ClientVariables& C = M.ClientVarSync.Clients[I];
                D.I(C.ClientNo);
                D.I(static_cast<int64_t>(C.Variables.size()));
                for (size_t J = 0; J < C.Variables.size(); ++J) {
                    DumpEntry(D, C.Variables[J]);
                }
            }
            break;
        case MessageKind::RoomObjects:
            D.D(M.RoomObjects.BroadcastTime);
            D.I(static_cast<int64_t>(M.RoomObjects.Objects.size()));
            for (size_t I = 0; I < M.RoomObjects.Objects.size(); ++I) {
                const ObjectStateData& O = M.RoomObjects.Objects[I];
                D.I(O.ObjectId);
                D.I(O.OwnerClientNo);
                D.I(O.PoseSeq);
                D.D(O.PoseTime);
                D.V3(O.Position);
                D.Q(O.Rotation);
            }
            break;
        case MessageKind::ObjectOwnershipChanged:
            D.I(M.OwnershipChanged.ObjectId);
            D.I(M.OwnershipChanged.NewOwnerClientNo);
            D.I(M.OwnershipChanged.PreviousOwnerClientNo);
            break;
        case MessageKind::ObjectOwnershipRejected:
            D.I(M.OwnershipRejected.ObjectId);
            D.I(M.OwnershipRejected.CurrentOwnerClientNo);
            D.I(M.OwnershipRejected.ReasonCode);
            break;
        case MessageKind::ClientHello:
            D.S(M.ClientHello.DeviceId);
            D.I(M.ClientHello.Flags);
            D.I(M.ClientHello.IsStealthMode ? 1 : 0);
            break;
        case MessageKind::GlobalVarSet:
            D.I(M.GlobalVarSet.SenderClientNo);
            D.S(M.GlobalVarSet.DeviceId);
            D.S(M.GlobalVarSet.VariableName);
            D.S(M.GlobalVarSet.VariableValue);
            break;
        case MessageKind::ClientVarSet:
            D.I(M.ClientVarSet.SenderClientNo);
            D.S(M.ClientVarSet.DeviceId);
            D.I(M.ClientVarSet.TargetClientNo);
            D.S(M.ClientVarSet.VariableName);
            D.S(M.ClientVarSet.VariableValue);
            break;
        case MessageKind::ClientVarClear:
            D.I(M.ClientVarClear.SenderClientNo);
            D.S(M.ClientVarClear.DeviceId);
            break;
        case MessageKind::ObjectPose:
            D.S(M.ObjectPose.DeviceId);
            D.I(M.ObjectPose.ObjectId);
            D.I(M.ObjectPose.PoseSeq);
            D.V3(M.ObjectPose.Position);
            D.Q(M.ObjectPose.Rotation);
            break;
        case MessageKind::ObjectOwnershipRequest:
            D.S(M.OwnershipRequest.DeviceId);
            D.I(M.OwnershipRequest.OperationType);
            D.I(M.OwnershipRequest.ObjectId);
            break;
        case MessageKind::Invalid:
            break;
    }
    return D.Text;
}

std::string KindName(MessageKind K) {
    switch (K) {
        case MessageKind::RoomPose: return "ROOM_POSE";
        case MessageKind::ClientPose: return "CLIENT_POSE";
        case MessageKind::Rpc: return "RPC";
        case MessageKind::DeviceIdMapping: return "DEVMAP";
        case MessageKind::GlobalVarSync: return "GVAR_SYNC";
        case MessageKind::ClientVarSync: return "CVAR_SYNC";
        case MessageKind::RoomObjects: return "ROOM_OBJECTS";
        case MessageKind::ObjectOwnershipChanged: return "OWN_CHANGED";
        case MessageKind::ObjectOwnershipRejected: return "OWN_REJECTED";
        case MessageKind::ClientHello: return "HELLO";
        case MessageKind::GlobalVarSet: return "GVAR_SET";
        case MessageKind::ClientVarSet: return "CVAR_SET";
        case MessageKind::ClientVarClear: return "CVAR_CLEAR";
        case MessageKind::ObjectPose: return "OBJECT_POSE";
        case MessageKind::ObjectOwnershipRequest: return "OWN_REQ";
        case MessageKind::Invalid: return "INVALID";
    }
    return "INVALID";
}

bool ReadLines(const char* Path, std::vector<std::string>& Lines) {
    std::ifstream In(Path);
    if (!In) {
        std::cerr << "cannot open " << Path << "\n";
        return false;
    }
    std::string Line;
    while (std::getline(In, Line)) {
        if (!Line.empty() && Line[0] != '#') {
            Lines.push_back(Line);
        }
    }
    return true;
}

int RunEncode(const char* Path) {
    std::vector<std::string> Lines;
    if (!ReadLines(Path, Lines)) {
        return 2;
    }
    for (size_t I = 0; I < Lines.size(); ++I) {
        std::string Id;
        std::vector<uint8_t> Bytes;
        if (EncodeCase(Lines[I], Id, Bytes)) {
            std::cout << Id << " OK " << Hex(Bytes.data(), Bytes.size()) << "\n";
        } else {
            std::cout << Id << " FAIL -\n";
        }
    }
    return 0;
}

int RunDecode(const char* Path) {
    std::vector<std::string> Lines;
    if (!ReadLines(Path, Lines)) {
        return 2;
    }
    for (size_t I = 0; I < Lines.size(); ++I) {
        Tokens T(Lines[I]);
        const std::string Id = T.Next();
        std::vector<uint8_t> Bytes;
        FromHex(T.Next(), Bytes);
        DecodedMessage M;
        std::string Err;
        if (Deserialize(Bytes.data(), Bytes.size(), M, &Err)) {
            std::cout << Id << " OK " << KindName(M.Kind) << DumpMessage(M) << "\n";
        } else {
            std::cout << Id << " FAIL " << Err << "\n";
        }
    }
    return 0;
}

int RunFuzz(const char* Path, uint32_t Seed, int Iterations) {
    std::vector<std::string> Lines;
    if (!ReadLines(Path, Lines)) {
        return 2;
    }
    std::vector<std::vector<uint8_t>> Messages;
    for (size_t I = 0; I < Lines.size(); ++I) {
        Tokens T(Lines[I]);
        T.Next();
        std::vector<uint8_t> Bytes;
        FromHex(T.Next(), Bytes);
        Messages.push_back(Bytes);
    }

    uint64_t Calls = 0;
    uint64_t Accepted = 0;
    uint64_t PrefixViolations = 0;
    DecodedMessage M;

    // 1. Every strict prefix of a valid message must be rejected (and must not crash).
    for (size_t I = 0; I < Messages.size(); ++I) {
        const std::vector<uint8_t>& Full = Messages[I];
        for (size_t Len = 0; Len < Full.size(); ++Len) {
            ++Calls;
            if (Deserialize(Full.data(), Len, M)) {
                ++PrefixViolations;
                if (PrefixViolations <= 10) {
                    std::cout << "prefix accepted: message " << I << " length " << Len << "/" << Full.size() << "\n";
                }
            }
        }
    }

    // 2. Random byte mutations and random truncations of valid messages.
    std::mt19937 Rng(Seed);
    for (int N = 0; N < Iterations && !Messages.empty(); ++N) {
        std::vector<uint8_t> Copy = Messages[Rng() % Messages.size()];
        if (Copy.empty()) {
            continue;
        }
        const uint32_t Flips = 1 + Rng() % 4;
        for (uint32_t K = 0; K < Flips; ++K) {
            Copy[Rng() % Copy.size()] = static_cast<uint8_t>(Rng());
        }
        if (Rng() % 4 == 0) {
            Copy.resize(Rng() % (Copy.size() + 1));
        }
        ++Calls;
        if (Deserialize(Copy.data(), Copy.size(), M)) {
            ++Accepted;
        }
    }

    // 3. Pure garbage, including every possible first byte with random tails.
    for (int N = 0; N < Iterations; ++N) {
        std::vector<uint8_t> Garbage(Rng() % 200);
        for (size_t K = 0; K < Garbage.size(); ++K) {
            Garbage[K] = static_cast<uint8_t>(Rng());
        }
        if (!Garbage.empty() && N % 3 == 0) {
            Garbage[0] = static_cast<uint8_t>(1 + (static_cast<uint32_t>(N) / 3) % 19);
            if (Garbage.size() > 1 && (N % 2) == 0) {
                Garbage[1] = PROTOCOL_VERSION;
            }
        }
        ++Calls;
        if (Deserialize(Garbage.data(), Garbage.size(), M)) {
            ++Accepted;
        }
    }
    ++Calls;
    Deserialize(nullptr, 0, M);

    std::cout << "fuzz: calls=" << Calls << " accepted_mutations=" << Accepted
              << " prefix_violations=" << PrefixViolations << "\n";
    return PrefixViolations == 0 ? 0 : 1;
}

}  // namespace

int main(int Argc, char** Argv) {
    if (Argc >= 3 && std::strcmp(Argv[1], "encode") == 0) {
        return RunEncode(Argv[2]);
    }
    if (Argc >= 3 && std::strcmp(Argv[1], "decode") == 0) {
        return RunDecode(Argv[2]);
    }
    if (Argc >= 5 && std::strcmp(Argv[1], "fuzz") == 0) {
        return RunFuzz(Argv[2], static_cast<uint32_t>(std::strtoul(Argv[3], nullptr, 10)),
                       static_cast<int>(std::strtol(Argv[4], nullptr, 10)));
    }
    std::cerr << "usage: wire_tool encode|decode <file> | fuzz <file> <seed> <iterations>\n";
    return 2;
}
