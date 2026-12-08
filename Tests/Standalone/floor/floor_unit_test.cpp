// floor_unit_test.cpp
// Unit tests of the moving floor core (NetSyncMovingFloor.*) and of its integration in NetSyncClientCore
// (system variables, boarding, floor id table). The integration part runs the core in offline mode, so no
// server is needed. Expected values are derived from MovingFloorManager.cs, NetSyncAvatar.cs
// (GetTransformData / FillFromTransform / BuildPoseFlags) and NetSyncMovingFloor.cs; the id parsing and the
// registry are additionally cross-checked against the original C# in Tests/Standalone/smoothing (make crosscheck).

#include "NetSyncClientCore.h"
#include "NetSyncMovingFloor.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

using namespace StylyNetSync;
using namespace StylyNetSync::Core;
using Wire::Quat;
using Wire::TransformData;
using Wire::Vec3;

namespace
{

int GFailures = 0;
int GChecks = 0;

#define CHECK(Cond)                                                                                                   \
	do                                                                                                                \
	{                                                                                                                 \
		++GChecks;                                                                                                    \
		if (!(Cond))                                                                                                  \
		{                                                                                                             \
			++GFailures;                                                                                              \
			std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #Cond);                                               \
		}                                                                                                             \
	} while (0)

#define CHECK_NEAR(A, B, Tol)                                                                                         \
	do                                                                                                                \
	{                                                                                                                 \
		++GChecks;                                                                                                    \
		const double ValA = static_cast<double>(A);                                                                   \
		const double ValB = static_cast<double>(B);                                                                   \
		if (!(std::fabs(ValA - ValB) <= static_cast<double>(Tol)))                                                    \
		{                                                                                                             \
			++GFailures;                                                                                              \
			std::printf("FAIL %s:%d: %s (%.9g) != %s (%.9g) +-%g\n", __FILE__, __LINE__, #A, ValA, #B, ValB,          \
			            static_cast<double>(Tol));                                                                    \
		}                                                                                                             \
	} while (0)

constexpr double Pi = 3.14159265358979323846;

Quat YawQuat(double Degrees)
{
	const double Half = Degrees * Pi / 360.0;
	return Quat(0.0f, static_cast<float>(std::sin(Half)), 0.0f, static_cast<float>(std::cos(Half)));
}

Quat AxisQuat(double X, double Y, double Z, double Degrees)
{
	const double Len = std::sqrt(X * X + Y * Y + Z * Z);
	const double Half = Degrees * Pi / 360.0;
	const double S = std::sin(Half) / Len;
	return Quat(static_cast<float>(X * S), static_cast<float>(Y * S), static_cast<float>(Z * S), static_cast<float>(std::cos(Half)));
}

double AngleBetween(const Quat& A, const Quat& B)
{
	// Both quaternions are normalised in double first: float products are only unit length to ~1e-7, which
	// acos amplifies near 0 degrees.
	const double LenA = std::sqrt(static_cast<double>(A.X) * A.X + static_cast<double>(A.Y) * A.Y + static_cast<double>(A.Z) * A.Z +
	                              static_cast<double>(A.W) * A.W);
	const double LenB = std::sqrt(static_cast<double>(B.X) * B.X + static_cast<double>(B.Y) * B.Y + static_cast<double>(B.Z) * B.Z +
	                              static_cast<double>(B.W) * B.W);
	double Dot = std::fabs((static_cast<double>(A.X) * B.X + static_cast<double>(A.Y) * B.Y + static_cast<double>(A.Z) * B.Z +
	                        static_cast<double>(A.W) * B.W) /
	                       (LenA * LenB));
	if (Dot > 1.0)
	{
		Dot = 1.0;
	}
	return std::acos(Dot) * 2.0 * 180.0 / Pi;
}

bool Parses(const std::string& Text, uint32_t Expected)
{
	uint32_t Value = 0xDEADBEEFu;
	const bool bOk = TryParseMovingFloorId(Text, Value);
	return bOk && Value == Expected;
}

bool Rejects(const std::string& Text)
{
	uint32_t Value = 0xDEADBEEFu;
	const bool bOk = TryParseMovingFloorId(Text, Value);
	return !bOk && Value == 0u;
}

// ---------------------------------------------------------------------------

void TestIds()
{
	// FormatFloorId: "(unassigned)" or 0x%08X; EncodeFloorId: "" or 0x%08X (MovingFloorManager.cs).
	CHECK(FormatMovingFloorId(0) == "(unassigned)");
	CHECK(FormatMovingFloorId(1) == "0x00000001");
	CHECK(FormatMovingFloorId(0xABCDu) == "0x0000ABCD");
	CHECK(FormatMovingFloorId(0xFFFFFFFFu) == "0xFFFFFFFF");
	CHECK(EncodeMovingFloorId(0).empty());
	CHECK(EncodeMovingFloorId(0xdeadbeefu) == "0xDEADBEEF");
	CHECK(std::string(MovingFloorClientVariableName) == "@system:movingFloor");
	CHECK(std::string(SystemVariablePrefix) == "@system:");

	// TryParseFloorId. Hex with 0x / 0X / #, decimal otherwise (uint.TryParse, invariant culture).
	CHECK(Parses("0x1F", 31));
	CHECK(Parses("0X1f", 31));
	CHECK(Parses("#1f", 31));
	CHECK(Parses("#1F", 31));
	CHECK(Parses("0xABCDEF12", 0xABCDEF12u));
	CHECK(Parses("0xFFFFFFFF", 0xFFFFFFFFu));
	CHECK(Parses("0x00000000000001", 1));            // leading zeros never overflow
	CHECK(Parses("0x0000000000000000000000FF", 255));
	CHECK(Parses("  0x1F  ", 31));                  // Trim()
	CHECK(Parses("0x 1F", 31));                     // NumberStyles.AllowLeadingWhite after the prefix
	CHECK(Parses("# ff ", 255));
	CHECK(Parses("12345", 12345));
	CHECK(Parses("+12", 12));                       // AllowLeadingSign
	CHECK(Parses("4294967295", 0xFFFFFFFFu));
	CHECK(Parses("\t7\n", 7));
	CHECK(Parses("00", 0) == false);                // the value 0 is "unassigned"
	CHECK(Parses("\xC2\xA0" "0x1F" "\xC2\xA0", 31)); // U+00A0 is trimmed by string.Trim()
	CHECK(Parses("\xE3\x80\x80" "0x1F", 31));        // U+3000 too
	CHECK(Parses(std::string("0x1F\0", 5), 31));     // .NET accepts trailing NUL characters
	CHECK(Parses(" \xE2\x80\xA8 12 \xE2\x80\xA9 ", 12)); // U+2028 / U+2029

	CHECK(Rejects(""));
	CHECK(Rejects("   "));
	CHECK(Rejects("\t\n"));
	CHECK(Rejects("0x"));
	CHECK(Rejects("#"));
	CHECK(Rejects("0"));
	CHECK(Rejects("0x0"));
	CHECK(Rejects("#0"));
	CHECK(Rejects("-0"));
	CHECK(Rejects("-5"));
	CHECK(Rejects("4294967296"));
	CHECK(Rejects("99999999999999999999"));
	CHECK(Rejects("0x100000000"));
	CHECK(Rejects("0xFFFFFFFFF"));
	CHECK(Rejects("0xG"));
	CHECK(Rejects("0x-1"));
	CHECK(Rejects("0x+1"));
	CHECK(Rejects("1e3"));
	CHECK(Rejects("1_0"));
	CHECK(Rejects("1 2"));
	CHECK(Rejects("- 5"));
	CHECK(Rejects("+0x10"));
	CHECK(Rejects("#0x10"));
	CHECK(Rejects("0x0x1"));
	CHECK(Rejects("ABCD"));                          // hex digits need a prefix
	CHECK(Rejects("\xEF\xBC\x90x1"));                // full width digit zero
	CHECK(Rejects("0x\xC2\xA0" "1F"));               // only ASCII white space is allowed inside
	CHECK(Rejects("\xD9\xA3"));                      // Arabic-Indic digit three
	CHECK(Rejects("42\xE2\x80\x8B"));                // zero width space is not white space

	// Encode -> parse round trip.
	for (const uint32_t Id : {1u, 2u, 255u, 0xABCDu, 0x7FFFFFFFu, 0x80000000u, 0xFFFFFFFFu})
	{
		CHECK(Parses(EncodeMovingFloorId(Id), Id));
		CHECK(Parses(FormatMovingFloorId(Id), Id));
	}
}

void TestYaw()
{
	// ExtractYawDegrees: yaw from the projected forward vector (MovingFloorManager.ExtractYawDegrees).
	CHECK_NEAR(ExtractYawDegrees(Quat()), 0.0, 1e-4);
	CHECK_NEAR(ExtractYawDegrees(YawQuat(90.0)), 90.0, 1e-3);
	CHECK_NEAR(ExtractYawDegrees(YawQuat(-45.0)), -45.0, 1e-3);
	CHECK_NEAR(std::fabs(ExtractYawDegrees(YawQuat(180.0))), 180.0, 1e-3);
	// Pitch and roll do not change the yaw.
	CHECK_NEAR(ExtractYawDegrees(Wire::QuaternionMultiply(YawQuat(30.0), AxisQuat(1, 0, 0, 20.0))), 30.0, 1e-2);
	// Looking straight up / down: forward projects to zero -> 0.
	CHECK_NEAR(ExtractYawDegrees(AxisQuat(1, 0, 0, -90.0)), 0.0, 1e-6);
	CHECK_NEAR(ExtractYawDegrees(AxisQuat(1, 0, 0, 90.0)), 0.0, 1e-6);
}

void TestFloorMath()
{
	// Floor at (10, 2, 5), yaw 90, uniform scale 1: local (1, 0, 0) -> (10, 2, 4) (x -> -z), local (0, 0, 1) -> (11, 2, 5).
	MovingFloorPose Floor(Vec3(10.0f, 2.0f, 5.0f), YawQuat(90.0));
	Vec3 P = MovingFloorTransformPoint(Floor, Vec3(1.0f, 0.0f, 0.0f));
	CHECK_NEAR(P.X, 10.0, 1e-5);
	CHECK_NEAR(P.Y, 2.0, 1e-5);
	CHECK_NEAR(P.Z, 4.0, 1e-5);
	P = MovingFloorTransformPoint(Floor, Vec3(0.0f, 0.0f, 1.0f));
	CHECK_NEAR(P.X, 11.0, 1e-5);
	CHECK_NEAR(P.Z, 5.0, 1e-5);

	// Scale is applied in local space before the rotation (TRS).
	Floor.Scale = Vec3(2.0f, 1.0f, 3.0f);
	P = MovingFloorTransformPoint(Floor, Vec3(1.0f, 1.0f, 1.0f)); // scaled (2,1,3) -> R90: (3, 1, -2) -> + (10,2,5)
	CHECK_NEAR(P.X, 13.0, 1e-5);
	CHECK_NEAR(P.Y, 3.0, 1e-5);
	CHECK_NEAR(P.Z, 3.0, 1e-5);
	const Vec3 Back = MovingFloorInverseTransformPoint(Floor, P);
	CHECK_NEAR(Back.X, 1.0, 1e-5);
	CHECK_NEAR(Back.Y, 1.0, 1e-5);
	CHECK_NEAR(Back.Z, 1.0, 1e-5);

	// World <-> local round trips over many poses, with scale and arbitrary 3D rotations.
	uint32_t State = 12345u;
	auto Rand = [&State]() {
		State = State * 1664525u + 1013904223u;
		return static_cast<double>(State >> 8) / 8388608.0 - 1.0;
	};
	double WorstPos = 0.0;
	double WorstRot = 0.0;
	for (int I = 0; I < 2000; ++I)
	{
		MovingFloorPose F;
		F.Position = Vec3(static_cast<float>(Rand() * 30), static_cast<float>(Rand() * 30), static_cast<float>(Rand() * 30));
		F.Rotation = AxisQuat(Rand() + 2.0, Rand(), Rand(), Rand() * 180.0);
		if (I % 2 == 0)
		{
			F.Scale = Vec3(static_cast<float>(1.0 + Rand() * 0.5), static_cast<float>(1.0 + Rand() * 0.5), static_cast<float>(1.0 + Rand() * 0.5));
		}
		TransformData World;
		World.Position = Vec3(static_cast<float>(Rand() * 30), static_cast<float>(Rand() * 3), static_cast<float>(Rand() * 30));
		World.Rotation = AxisQuat(Rand(), Rand() + 1.5, Rand(), Rand() * 180.0);
		const TransformData Local = MovingFloorWorldToLocal(F, World);
		const TransformData Again = MovingFloorLocalToWorld(F, Local);
		WorstPos = (std::max)(WorstPos, static_cast<double>(std::fabs(Again.Position.X - World.Position.X)));
		WorstPos = (std::max)(WorstPos, static_cast<double>(std::fabs(Again.Position.Y - World.Position.Y)));
		WorstPos = (std::max)(WorstPos, static_cast<double>(std::fabs(Again.Position.Z - World.Position.Z)));
		WorstRot = (std::max)(WorstRot, AngleBetween(Again.Rotation, World.Rotation));
	}
	CHECK(WorstPos < 2e-4);
	CHECK(WorstRot < 0.01);

	// A pose standing on the floor keeps its floor-local value while the floor moves: local -> world(F1) ->
	// local(F1) is the identity, and the world pose moves with the floor.
	TransformData Local;
	Local.Position = Vec3(0.5f, 1.7f, -0.25f);
	Local.Rotation = YawQuat(20.0);
	const MovingFloorPose F1(Vec3(0, 0, 0), YawQuat(0.0));
	const MovingFloorPose F2(Vec3(5, 0, 0), YawQuat(90.0));
	const TransformData W1 = MovingFloorLocalToWorld(F1, Local);
	const TransformData W2 = MovingFloorLocalToWorld(F2, Local);
	CHECK_NEAR(W1.Position.X, 0.5, 1e-5);
	CHECK_NEAR(W2.Position.X, 5.0 - 0.25, 1e-5); // z -> +x ... (0.5, ., -0.25): x' = x*cos + z*sin = -0.25
	CHECK_NEAR(W2.Position.Z, -0.5, 1e-5);
	CHECK_NEAR(AngleBetween(W2.Rotation, YawQuat(110.0)), 0.0, 0.01);
}

void TestCarryRig()
{
	// NetSyncMovingFloor.UpdateLocalXRRigRootPose: the rig keeps its pose relative to the floor.
	const MovingFloorPose Prev(Vec3(1.0f, 0.0f, 2.0f), YawQuat(10.0));
	const MovingFloorPose Cur(Vec3(4.0f, 0.5f, -3.0f), YawQuat(55.0));
	TransformData Rig;
	Rig.Position = Vec3(2.0f, 0.0f, 3.5f);
	Rig.Rotation = YawQuat(25.0);
	const TransformData RigLocalBefore = MovingFloorWorldToLocal(Prev, Rig);
	MovingFloorCarryRig(Prev, Cur, Rig);
	const TransformData RigLocalAfter = MovingFloorWorldToLocal(Cur, Rig);
	CHECK_NEAR(RigLocalAfter.Position.X, RigLocalBefore.Position.X, 1e-4);
	CHECK_NEAR(RigLocalAfter.Position.Y, RigLocalBefore.Position.Y, 1e-4);
	CHECK_NEAR(RigLocalAfter.Position.Z, RigLocalBefore.Position.Z, 1e-4);
	CHECK_NEAR(AngleBetween(RigLocalAfter.Rotation, RigLocalBefore.Rotation), 0.0, 0.01);

	// No floor motion: nothing changes.
	TransformData Rig2;
	Rig2.Position = Vec3(2.0f, 0.0f, 3.5f);
	Rig2.Rotation = YawQuat(25.0);
	MovingFloorCarryRig(Prev, Prev, Rig2);
	CHECK_NEAR(Rig2.Position.X, 2.0, 1e-5);
	CHECK_NEAR(Rig2.Position.Z, 3.5, 1e-5);
	CHECK_NEAR(AngleBetween(Rig2.Rotation, YawQuat(25.0)), 0.0, 0.01);
}

// ---------------------------------------------------------------------------

LocalPoseSource MakeSource(int VirtualCount)
{
	LocalPoseSource S;
	S.bHasHead = true;
	S.bRightValid = true;
	S.bLeftValid = true;
	S.Head.Position = Vec3(2.0f, 1.7f, -1.0f);
	S.Head.Rotation = YawQuat(30.0);
	S.RightHand.Position = Vec3(2.3f, 1.2f, -0.8f);
	S.RightHand.Rotation = YawQuat(40.0);
	S.LeftHand.Position = Vec3(1.7f, 1.2f, -0.8f);
	S.LeftHand.Rotation = YawQuat(50.0);
	for (int I = 0; I < VirtualCount; ++I)
	{
		LocalPoseSource::VirtualSlot Slot;
		Slot.World.Position = Vec3(static_cast<float>(I), 0.5f, 3.0f);
		Slot.World.Rotation = YawQuat(10.0 * I);
		S.Virtuals.push_back(Slot);
	}
	S.Physical.Position = Vec3(0.4f, 1.6f, -0.2f);
	S.Physical.Rotation = YawQuat(70.0);
	S.XrOriginDeltaPosition = Vec3(3.0f, 0.0f, 1.0f);
	S.XrOriginDeltaYaw = 15.0f;
	return S;
}

void TestSendSide()
{
	using namespace Wire;
	constexpr uint8_t Phys = PoseFlags::PhysicalValid;
	constexpr uint8_t Head = PoseFlags::HeadValid;
	constexpr uint8_t Right = PoseFlags::RightValid;
	constexpr uint8_t Left = PoseFlags::LeftValid;
	constexpr uint8_t Virt = PoseFlags::VirtualsValid;
	constexpr uint8_t Floor = PoseFlags::MovingFloorLocal;

	// BuildPoseFlags (NetSyncAvatar.cs).
	LocalPoseSource S = MakeSource(2);
	CHECK(BuildLocalPoseFlags(S, false) == (Phys | Head | Right | Left | Virt));
	CHECK(BuildLocalPoseFlags(S, true) == (Phys | Head | Right | Left | Virt | Floor));
	S.bRightValid = false;
	CHECK(BuildLocalPoseFlags(S, false) == (Phys | Head | Left | Virt));
	S.bLeftValid = false;
	S.Virtuals.clear();
	CHECK(BuildLocalPoseFlags(S, false) == (Phys | Head));
	S.bHasHead = false; // hands / virtuals need a head
	S.bRightValid = true;
	S.bLeftValid = true;
	S.Virtuals.resize(1);
	CHECK(BuildLocalPoseFlags(S, false) == Phys);
	S.bStealth = true; // stealth is only the IsStealth bit, even on a floor
	CHECK(BuildLocalPoseFlags(S, true) == PoseFlags::IsStealth);

	// World space (no floor): poses pass through, the physical slot carries the XR origin delta.
	{
		const LocalPoseSource W = MakeSource(2);
		ClientTransformData Out;
		CHECK(BuildLocalPoseForSend(W, nullptr, Out));
		CHECK((Out.Flags & Floor) == 0);
		CHECK_NEAR(Out.Head.Position.X, 2.0, 1e-6);
		CHECK_NEAR(Out.RightHand.Position.Z, -0.8, 1e-6);
		CHECK(Out.Virtuals.size() == 2);
		CHECK_NEAR(Out.XrOriginDeltaPosition.X, 3.0, 1e-6);
		CHECK_NEAR(Out.XrOriginDeltaYaw, 15.0, 1e-6);
		std::vector<uint8_t> Bytes;
		SerializeClientPose(Bytes, Out);
		DecodedMessage Msg;
		CHECK(Deserialize(Bytes.data(), Bytes.size(), Msg) && Msg.Kind == MessageKind::ClientPose);
		CHECK((Msg.ClientPose.Flags & Floor) == 0);
		CHECK_NEAR(Msg.ClientPose.XrOriginDeltaPosition.X, 3.0, 0.011);
		CHECK_NEAR(Msg.ClientPose.XrOriginDeltaYaw, 15.0, 0.11);
		CHECK_NEAR(Msg.ClientPose.Head.Position.X, 2.0, 0.011);
	}

	// On a floor: head / hands / virtuals become floor local, flags carry MovingFloorLocal, the wire physical
	// slot carries the physical pose (1 cm position, yaw only) instead of the XR origin delta.
	{
		const LocalPoseSource W = MakeSource(2);
		MovingFloorPose F(Vec3(10.0f, 0.0f, 5.0f), YawQuat(90.0));
		ClientTransformData Out;
		CHECK(BuildLocalPoseForSend(W, &F, Out));
		CHECK((Out.Flags & Floor) != 0);
		// head world (2, 1.7, -1): R90^-1 * (-8, 1.7, -6): x' = x*cos - z*sin... verified by the round trip below
		const TransformData BackHead = MovingFloorLocalToWorld(F, Out.Head);
		CHECK_NEAR(BackHead.Position.X, 2.0, 1e-4);
		CHECK_NEAR(BackHead.Position.Y, 1.7, 1e-4);
		CHECK_NEAR(BackHead.Position.Z, -1.0, 1e-4);
		CHECK_NEAR(AngleBetween(BackHead.Rotation, YawQuat(30.0)), 0.0, 0.01);
		// rotation = floor^-1 * world = yaw(30 - 90) = yaw -60
		CHECK_NEAR(AngleBetween(Out.Head.Rotation, YawQuat(-60.0)), 0.0, 0.01);
		// position: InverseTransformPoint((2,1.7,-1) - (10,0,5)) = R-90 * (-8, 1.7, -6) = (x*cos(-90)+z*sin(-90), y, -x*sin(-90)+z*cos(-90)) = (6, 1.7, -8)
		CHECK_NEAR(Out.Head.Position.X, 6.0, 1e-4);
		CHECK_NEAR(Out.Head.Position.Y, 1.7, 1e-4);
		CHECK_NEAR(Out.Head.Position.Z, -8.0, 1e-4);
		const TransformData BackVirtual = MovingFloorLocalToWorld(F, Out.Virtuals[1]);
		CHECK_NEAR(BackVirtual.Position.X, 1.0, 1e-4);
		CHECK_NEAR(BackVirtual.Position.Z, 3.0, 1e-4);
		CHECK(Out.Physical.Position.X == 0.4f); // physical is passed through untouched

		std::vector<uint8_t> Bytes;
		SerializeClientPose(Bytes, Out);
		DecodedMessage Msg;
		CHECK(Deserialize(Bytes.data(), Bytes.size(), Msg) && Msg.Kind == MessageKind::ClientPose);
		CHECK((Msg.ClientPose.Flags & Floor) != 0);
		CHECK_NEAR(Msg.ClientPose.Physical.Position.X, 0.4, 0.011);
		CHECK_NEAR(Msg.ClientPose.Physical.Position.Y, 1.6, 0.011);
		CHECK_NEAR(Msg.ClientPose.Physical.Position.Z, -0.2, 0.011);
		CHECK_NEAR(AngleBetween(Msg.ClientPose.Physical.Rotation, YawQuat(70.0)), 0.0, 0.2);
		CHECK_NEAR(Msg.ClientPose.Head.Position.X, 6.0, 0.011);
		CHECK_NEAR(Msg.ClientPose.Head.Position.Z, -8.0, 0.011);
		// The wire carries the floor local right hand relative to the floor local head: round trip it.
		const TransformData BackRight = MovingFloorLocalToWorld(F, Msg.ClientPose.RightHand);
		CHECK_NEAR(BackRight.Position.X, 2.3, 0.02);
		CHECK_NEAR(BackRight.Position.Z, -0.8, 0.02);
	}

	// Missing parts are zero / identity and never floor localised (FillFromTransform with a null Transform).
	{
		LocalPoseSource W = MakeSource(2);
		W.bRightValid = false;
		W.Virtuals[0].bPresent = false;
		MovingFloorPose F(Vec3(10.0f, 0.0f, 5.0f), YawQuat(90.0));
		ClientTransformData Out;
		BuildLocalPoseForSend(W, &F, Out);
		CHECK(Out.RightHand.Position.X == 0.0f && Out.RightHand.Position.Y == 0.0f && Out.RightHand.Position.Z == 0.0f);
		CHECK(Out.RightHand.Rotation.W == 1.0f);
		CHECK(Out.Virtuals.size() == 2 && Out.Virtuals[0].Position.X == 0.0f && Out.Virtuals[0].Position.Z == 0.0f);
		CHECK((Out.Flags & PoseFlags::RightValid) == 0 && (Out.Flags & PoseFlags::LeftValid) != 0);
	}

	// Stealth: flags only.
	{
		LocalPoseSource W = MakeSource(1);
		W.bStealth = true;
		ClientTransformData Out;
		CHECK(!BuildLocalPoseForSend(W, nullptr, Out));
		CHECK(Out.Flags == PoseFlags::IsStealth);
	}
}

// ---------------------------------------------------------------------------

struct FloorNode
{
	MovingFloorPose Pose;
	bool bGone = false;
};

MovingFloorPoseResolver ResolverFor(FloorNode* Node)
{
	return [Node](MovingFloorPose& Out) {
		if (Node->bGone)
		{
			return false;
		}
		Out = Node->Pose;
		return true;
	};
}

void TestRegistry()
{
	std::vector<std::string> Warnings;
	MovingFloorRegistry Registry([&Warnings](const std::string& Text) { Warnings.push_back(Text); });
	FloorNode A;
	A.Pose = MovingFloorPose(Vec3(1, 2, 3), YawQuat(45.0));
	FloorNode B;
	B.Pose = MovingFloorPose(Vec3(-1, 0, 0), Quat());

	CHECK(!Registry.RegisterFloor(0, &A, ResolverFor(&A)));         // id 0
	CHECK(!Registry.RegisterFloor(1, nullptr, ResolverFor(&A)));    // null owner
	CHECK(!Registry.RegisterFloor(1, &A, MovingFloorPoseResolver())); // empty resolver
	CHECK(Registry.RegisterFloor(1, &A, ResolverFor(&A)));
	CHECK(Registry.RegisterFloor(1, &A, ResolverFor(&A)));          // idempotent for the same owner
	CHECK(!Registry.RegisterFloor(1, &B, ResolverFor(&B)) && Warnings.size() == 1);
	CHECK(Warnings[0] == "[NetSync] Moving floor id '0x00000001' is already registered to a different Transform. Ignoring duplicate registration.");
	CHECK(Registry.IsFloorRegistered(1) && !Registry.IsFloorRegistered(2) && !Registry.IsFloorRegistered(0));

	// Boarding needs a registered floor.
	CHECK(!Registry.BoardLocal(0));
	CHECK(!Registry.BoardLocal(2));
	CHECK(!Registry.HasLocalFloor() && Registry.LocalFloorId() == 0);
	CHECK(Registry.BoardLocal(1));
	CHECK(Registry.HasLocalFloor() && Registry.LocalFloorId() == 1);
	MovingFloorPose Pose;
	CHECK(Registry.TryGetLocalFloor(Pose) && Pose.Position.X == 1.0f);
	A.Pose.Position.X = 7.0f; // resolved at use time: the floor moved
	CHECK(Registry.TryGetLocalFloor(Pose) && Pose.Position.X == 7.0f);
	A.bGone = true; // the floor object is destroyed: still "on the floor" by id, but no pose
	CHECK(Registry.HasLocalFloor() && !Registry.TryGetLocalFloor(Pose));
	CHECK(!Registry.IsFloorRegistered(1) && !Registry.BoardLocal(1));
	A.bGone = false;
	Registry.LeaveLocal();
	CHECK(!Registry.HasLocalFloor() && !Registry.TryGetLocalFloor(Pose));

	// A destroyed floor can be replaced by another owner without a warning.
	A.bGone = true;
	CHECK(Registry.RegisterFloor(1, &B, ResolverFor(&B)) && Warnings.size() == 1);
	A.bGone = false;

	// Client table: warn once per (client, floor); every change of the client's id re-arms the warning.
	Warnings.clear();
	Registry.SetClientFloorId(0, std::string("0x1"));      // ignored
	Registry.SetClientFloorId(-3, std::string("0x1"));     // ignored
	CHECK(Registry.GetClientFloorId(0) == 0 && Registry.GetClientFloorId(-3) == 0);
	CHECK(!Registry.TryGetFloorForClient(5, true, Pose) && Warnings.size() == 1);
	CHECK(Warnings[0] == "[NetSync] Moving-floor-local pose received for client#5, but @system:movingFloor is missing. "
	                     "Holding the last applied avatar pose until the floor id is received.");
	CHECK(!Registry.TryGetFloorForClient(5, true, Pose) && Warnings.size() == 1); // once
	CHECK(!Registry.TryGetFloorForClient(5, false, Pose) && Warnings.size() == 1);
	Registry.SetClientFloorId(5, std::string("0x9"));
	CHECK(Registry.GetClientFloorId(5) == 9);
	CHECK(!Registry.TryGetFloorForClient(5, false, Pose) && Warnings.size() == 2); // unregistered floor warns even without bWarn
	CHECK(Warnings[1] == "[NetSync] Moving floor '0x00000009' for client#5 is not registered. Holding the last applied avatar pose until it is registered.");
	CHECK(!Registry.TryGetFloorForClient(5, true, Pose) && Warnings.size() == 2);
	FloorNode C;
	C.Pose = MovingFloorPose(Vec3(0, 9, 0), Quat());
	CHECK(Registry.RegisterFloor(9, &C, ResolverFor(&C)));
	CHECK(Registry.TryGetFloorForClient(5, true, Pose) && Pose.Position.Y == 9.0f);
	Registry.SetClientFloorId(5, std::string("not-an-id"));
	CHECK(Registry.GetClientFloorId(5) == 0 && Warnings.size() == 3);
	CHECK(Warnings[2] == "[NetSync] Ignoring invalid moving floor id 'not-an-id' for client#5.");
	Registry.SetClientFloorId(5, std::string("0x9"));
	Registry.SetClientFloorId(5, std::optional<std::string>()); // null removes
	CHECK(Registry.GetClientFloorId(5) == 0);
	Registry.SetClientFloorId(5, std::string("0x9"));
	Registry.SetClientFloorId(5, std::string()); // "" removes
	CHECK(Registry.GetClientFloorId(5) == 0);
	Registry.SetClientFloorId(5, std::string("0x9"));
	Registry.RemoveClient(5);
	CHECK(Registry.GetClientFloorId(5) == 0);

	// ClearClientStates: ids and warnings, the local boarding only on request.
	Registry.SetClientFloorId(6, std::string("0x9"));
	CHECK(Registry.BoardLocal(9));
	Registry.ClearClientStates(false);
	CHECK(Registry.GetClientFloorId(6) == 0 && Registry.HasLocalFloor());
	Registry.ClearClientStates(true);
	CHECK(!Registry.HasLocalFloor());

	// Unregister removes the floor.
	Registry.UnregisterFloor(0);
	Registry.UnregisterFloor(9);
	CHECK(!Registry.IsFloorRegistered(9));
}

// ---------------------------------------------------------------------------
// NetSyncClientCore integration (offline mode: no server needed)
// ---------------------------------------------------------------------------

struct CoreHarness
{
	NetSyncClientCore Core;
	std::vector<std::string> Log;
	std::vector<std::string> Events; // "sys:..." / "pub:..." in call order
	double Now = 1000.0;

	CoreHarness() : Core(Net::StreamSocketFactory())
	{
		Core.SetLogCallback([this](int Level, const std::string& Text) {
			if (Level >= Net::LogWarning)
			{
				Log.push_back(Text);
			}
		});
		Core.Callbacks.OnSystemClientVariableChanged = [this](int ClientNo, const std::string& Name, const std::optional<std::string>& OldValue,
														  const std::optional<std::string>& NewValue) {
			Events.push_back("sys:" + std::to_string(ClientNo) + ":" + Name + ":" + (OldValue ? *OldValue : "~") + ":" + (NewValue ? *NewValue : "~"));
		};
		Core.Callbacks.OnClientVariableChanged = [this](int ClientNo, const std::string& Name, const std::optional<std::string>& OldValue,
													  const std::optional<std::string>& NewValue) {
			Events.push_back("pub:" + std::to_string(ClientNo) + ":" + Name + ":" + (OldValue ? *OldValue : "~") + ":" + (NewValue ? *NewValue : "~"));
		};
	}

	bool Start()
	{
		NetSyncClientConfig Config;
		Config.DeviceId = "floor-test-device";
		Config.bOfflineMode = true;
		if (!Core.Start(Config))
		{
			return false;
		}
		Tick();
		return true;
	}

	void Tick()
	{
		Now += 0.016;
		Core.Tick(Now);
	}
};

void TestCoreFloorApi()
{
	CoreHarness H;
	CHECK(H.Start());
	CHECK(H.Core.IsReady() && H.Core.GetClientNo() == 1);
	H.Events.clear();

	FloorNode Floor;
	Floor.Pose = MovingFloorPose(Vec3(10, 0, 5), YawQuat(90.0));
	const uint32_t Id = 0xABCDu;

	// Boarding before registering fails with the Unity warning.
	CHECK(!H.Core.BoardLocalAvatarOnMovingFloor(Id));
	CHECK(H.Log.size() == 1 && H.Log[0] == "[NetSync] BoardLocalAvatarOnMovingFloor failed. Register moving floor '0x0000ABCD' before boarding.");
	CHECK(!H.Core.IsLocalAvatarOnMovingFloor() && H.Core.GetLocalMovingFloorId() == 0);
	CHECK(!H.Core.IsLocalAvatarOnMovingFloorId(Id) && !H.Core.IsLocalAvatarOnMovingFloorId(0));
	CHECK(H.Events.empty());

	// Register + board: the system variable is set, its change fires the system event BEFORE the public one,
	// and the floor id table of the local client is updated.
	CHECK(H.Core.RegisterMovingFloor(Id, &Floor, ResolverFor(&Floor)));
	CHECK(H.Core.BoardLocalAvatarOnMovingFloor(Id));
	CHECK(H.Core.IsLocalAvatarOnMovingFloor() && H.Core.GetLocalMovingFloorId() == Id);
	CHECK(H.Core.IsLocalAvatarOnMovingFloorId(Id) && !H.Core.IsLocalAvatarOnMovingFloorId(Id + 1));
	CHECK(H.Events.size() == 2);
	CHECK(H.Events.size() == 2 && H.Events[0] == "sys:1:movingFloor:~:0x0000ABCD");
	CHECK(H.Events.size() == 2 && H.Events[1] == "pub:1:@system:movingFloor:~:0x0000ABCD");
	bool bFound = false;
	CHECK(H.Core.GetSystemClientVariable("movingFloor", std::string("none"), &bFound) == "0x0000ABCD" && bFound);
	CHECK(H.Core.GetClientVariable("@system:movingFloor") == "0x0000ABCD");
	CHECK(H.Core.GetSystemClientVariable("movingFloor", 1) == "0x0000ABCD");
	CHECK(H.Core.GetMovingFloorIdForClient(1) == Id);
	MovingFloorPose Pose;
	CHECK(H.Core.TryGetMovingFloorForClient(1, true, Pose) && Pose.Position.X == 10.0f);
	CHECK(H.Core.TryGetLocalMovingFloor(Pose) && Pose.Position.Z == 5.0f);

	// The send helper floor-localises: PosesSent counts, stealth refuses.
	{
		LocalPoseSource Source = MakeSource(1);
		const uint64_t Before = H.Core.GetStats().PosesSent;
		CHECK(H.Core.UpdateLocalPoseFromWorld(Source, H.Now));
		CHECK(H.Core.GetStats().PosesSent == Before + 1);
	}

	// Another client's floor id arrives through the variable (offline mode may set any client number).
	H.Events.clear();
	CHECK(H.Core.SetClientVariable("@system:movingFloor", "0x00000002", 7));
	CHECK(H.Core.GetMovingFloorIdForClient(7) == 2);
	CHECK(H.Events.size() == 2 && H.Events[0] == "sys:7:movingFloor:~:0x00000002");
	H.Log.clear();
	CHECK(!H.Core.TryGetMovingFloorForClient(7, true, Pose)); // floor 2 is not registered here
	CHECK(H.Log.size() == 1 && H.Log[0] == "[NetSync] Moving floor '0x00000002' for client#7 is not registered. Holding the last applied avatar pose until it is registered.");
	CHECK(!H.Core.TryGetMovingFloorForClient(7, true, Pose) && H.Log.size() == 1); // warn once
	FloorNode Floor2;
	Floor2.Pose = MovingFloorPose(Vec3(0, 3, 0), Quat());
	CHECK(H.Core.RegisterMovingFloor(2, &Floor2, ResolverFor(&Floor2)));
	CHECK(H.Core.TryGetMovingFloorForClient(7, true, Pose) && Pose.Position.Y == 3.0f);
	// An unparsable id logs a warning and removes the entry.
	H.Log.clear();
	CHECK(H.Core.SetClientVariable("@system:movingFloor", "nonsense", 7));
	CHECK(H.Core.GetMovingFloorIdForClient(7) == 0 && H.Log.size() == 1);
	CHECK(H.Log[0] == "[NetSync] Ignoring invalid moving floor id 'nonsense' for client#7.");

	// Leaving: the variable becomes "" (NOT removed) and the id table entry goes away.
	H.Events.clear();
	H.Core.LeaveLocalAvatarFromMovingFloor();
	CHECK(!H.Core.IsLocalAvatarOnMovingFloor());
	CHECK(H.Core.GetClientVariable("@system:movingFloor", std::string("none"), &bFound) == "" && bFound);
	CHECK(H.Core.GetMovingFloorIdForClient(1) == 0);
	CHECK(H.Events.size() == 2 && H.Events[0] == "sys:1:movingFloor:0x0000ABCD:");
	CHECK(!H.Core.TryGetLocalMovingFloor(Pose));

	// Unregistering the floor under the local avatar takes it off the floor (Unity UnregisterMovingFloor).
	CHECK(H.Core.BoardLocalAvatarOnMovingFloor(Id));
	H.Events.clear();
	H.Core.UnregisterMovingFloor(Id);
	CHECK(!H.Core.IsLocalAvatarOnMovingFloor());
	CHECK(H.Core.GetClientVariable("@system:movingFloor") == "");
	CHECK(H.Events.size() == 2 && H.Events[0] == "sys:1:movingFloor:0x0000ABCD:");
	CHECK(!H.Core.BoardLocalAvatarOnMovingFloor(Id)); // no longer registered

	// Register + board in one call; when the floor object disappears the id stays but there is no pose.
	CHECK(H.Core.BoardLocalAvatarOnMovingFloor(Id, &Floor, ResolverFor(&Floor)));
	CHECK(H.Core.IsLocalAvatarOnMovingFloor());
	Floor.bGone = true;
	CHECK(H.Core.IsLocalAvatarOnMovingFloor() && !H.Core.TryGetLocalMovingFloor(Pose));
	CHECK(!H.Core.BoardLocalAvatarOnMovingFloor(0x77u, &Floor, ResolverFor(&Floor))); // a gone floor cannot register
	CHECK(H.Log.back() == "[NetSync] BoardLocalAvatarOnMovingFloor failed. floorId and floor must be valid.");
	{
		// With a gone floor the pose goes out in world space (TryGetLocalMovingFloor is false): same counters.
		LocalPoseSource Source = MakeSource(0);
		const uint64_t Before = H.Core.GetStats().PosesSent;
		H.Now += 2.0;
		CHECK(H.Core.UpdateLocalPoseFromWorld(Source, H.Now));
		CHECK(H.Core.GetStats().PosesSent == Before + 1);
	}
	Floor.bGone = false;

	// ClearMyClientVariables removes the variable (event with null) and with it the id table entry.
	H.Events.clear();
	CHECK(H.Core.GetMovingFloorIdForClient(1) == Id);
	CHECK(H.Core.ClearMyClientVariables());
	CHECK(H.Core.GetMovingFloorIdForClient(1) == 0);
	CHECK(!H.Events.empty() && H.Events[0] == "sys:1:movingFloor:0x0000ABCD:~");
	// ...but the local boarding is separate state, exactly like Unity.
	CHECK(H.Core.IsLocalAvatarOnMovingFloor());
	H.Core.Stop();
}

void TestSystemVariables()
{
	CoreHarness H;
	CHECK(H.Start());
	H.Events.clear();

	// The public SetClientVariable accepts "@system:" names; helper adds the prefix (once).
	CHECK(H.Core.SetClientVariable("@system:alpha", "1"));
	CHECK(H.Core.SetSystemClientVariable("beta", "2"));
	CHECK(H.Core.SetSystemClientVariable("@system:gamma", "3"));
	CHECK(H.Core.GetClientVariable("@system:beta") == "2");
	CHECK(H.Core.GetClientVariable("@system:gamma") == "3");
	CHECK(H.Core.GetSystemClientVariable("alpha") == "1");
	CHECK(H.Core.GetSystemClientVariable("beta", 1) == "2");
	CHECK(H.Core.GetSystemClientVariable("missing", std::string("dflt")) == "dflt");
	CHECK(H.Core.SetSystemClientVariable("beta", "20", 9));
	CHECK(H.Core.GetSystemClientVariable("beta", 9) == "20");
	// System events carry the name without the prefix; the public event still sees every change.
	CHECK(H.Events.size() == 8);
	CHECK(H.Events.size() >= 2 && H.Events[0] == "sys:1:alpha:~:1" && H.Events[1] == "pub:1:@system:alpha:~:1");
	CHECK(H.Events.size() >= 6 && H.Events[4] == "sys:1:gamma:~:3" && H.Events[5] == "pub:1:@system:gamma:~:3");
	// Unchanged writes fire nothing; ordinary variables never reach the system event.
	H.Events.clear();
	CHECK(H.Core.SetSystemClientVariable("beta", "2"));
	CHECK(H.Events.empty());
	CHECK(H.Core.SetClientVariable("plain", "x"));
	CHECK(H.Events.size() == 1 && H.Events[0] == "pub:1:plain:~:x");

	// Limits: the prefix counts towards the 64 unit name limit and system variables towards the 100 limit.
	CHECK(H.Core.SetClientVariable("@system:" + std::string(56, 'n'), "v"));
	CHECK(!H.Core.SetClientVariable("@system:" + std::string(57, 'n'), "v"));
	// Currently: alpha, beta, gamma, plain, n*56 = 5 variables of client 1. Fill up to 100.
	int Accepted = 0;
	for (int I = 0; I < 100; ++I)
	{
		if (H.Core.SetClientVariable("v" + std::to_string(I), "1"))
		{
			++Accepted;
		}
	}
	CHECK(Accepted == 95);
	CHECK(H.Core.GetAllClientVariables(1).size() == 100);
	CHECK(!H.Core.SetSystemClientVariable("movingFloor", "0x1")); // the 101st variable: refused like any other
	CHECK(H.Core.SetSystemClientVariable("alpha", "changed"));     // existing names can still be updated
	H.Core.Stop();
}

} // namespace

int main()
{
	TestIds();
	TestYaw();
	TestFloorMath();
	TestCarryRig();
	TestSendSide();
	TestRegistry();
	TestCoreFloorApi();
	TestSystemVariables();
	std::printf("%d checks, %d failures\n", GChecks, GFailures);
	if (GFailures == 0)
	{
		std::printf("FLOOR UNIT TESTS PASSED\n");
		return 0;
	}
	return 1;
}
