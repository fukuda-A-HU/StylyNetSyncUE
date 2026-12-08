// NetSyncMovingFloor.cpp
// Ported from STYLY-NetSync MovingFloorManager.cs / NetSyncAvatar.cs / NetSyncTransformApplier.cs /
// NetSyncMovingFloor.cs (Apache-2.0), modified: see NetSyncMovingFloor.h.

#include "NetSyncMovingFloor.h"

#include <cmath>
#include <cstdio>
#include <iterator>

namespace StylyNetSync
{
namespace Core
{
namespace
{

constexpr float FloorRad2Deg = 57.29578f;

// ---- .NET string helpers (UTF-8 in, .NET semantics) ----

// char.IsWhiteSpace for one UTF-16 code unit (all white space characters are in the BMP).
bool FloorIsDotNetWhiteSpace(uint32_t C)
{
	return (C >= 0x0009u && C <= 0x000Du) || C == 0x0020u || C == 0x0085u || C == 0x00A0u || C == 0x1680u ||
		(C >= 0x2000u && C <= 0x200Au) || C == 0x2028u || C == 0x2029u || C == 0x202Fu || C == 0x205Fu || C == 0x3000u;
}

// Decodes the code point that starts at Index. Invalid sequences yield 0xFFFFFFFF with length 1.
uint32_t FloorDecodeAt(const std::string& S, size_t Index, size_t& OutLength)
{
	const unsigned char B0 = static_cast<unsigned char>(S[Index]);
	OutLength = 1;
	if (B0 < 0x80u)
	{
		return B0;
	}
	size_t Need = 0;
	uint32_t Code = 0;
	if ((B0 & 0xE0u) == 0xC0u)
	{
		Need = 1;
		Code = B0 & 0x1Fu;
	}
	else if ((B0 & 0xF0u) == 0xE0u)
	{
		Need = 2;
		Code = B0 & 0x0Fu;
	}
	else if ((B0 & 0xF8u) == 0xF0u)
	{
		Need = 3;
		Code = B0 & 0x07u;
	}
	else
	{
		return 0xFFFFFFFFu;
	}
	if (Index + Need >= S.size())
	{
		return 0xFFFFFFFFu;
	}
	for (size_t K = 1; K <= Need; ++K)
	{
		const unsigned char B = static_cast<unsigned char>(S[Index + K]);
		if ((B & 0xC0u) != 0x80u)
		{
			return 0xFFFFFFFFu;
		}
		Code = (Code << 6) | (B & 0x3Fu);
	}
	OutLength = Need + 1;
	return Code;
}

// string.Trim(): removes leading and trailing char.IsWhiteSpace characters.
std::string FloorTrimDotNet(const std::string& S)
{
	size_t Begin = 0;
	while (Begin < S.size())
	{
		size_t Length = 0;
		const uint32_t Code = FloorDecodeAt(S, Begin, Length);
		if (!FloorIsDotNetWhiteSpace(Code))
		{
			break;
		}
		Begin += Length;
	}
	// Walk backwards over code points.
	size_t End = S.size();
	while (End > Begin)
	{
		size_t Start = End - 1;
		while (Start > Begin && (static_cast<unsigned char>(S[Start]) & 0xC0u) == 0x80u)
		{
			--Start;
		}
		size_t Length = 0;
		const uint32_t Code = FloorDecodeAt(S, Start, Length);
		if (Start + Length != End || !FloorIsDotNetWhiteSpace(Code))
		{
			break;
		}
		End = Start;
	}
	return S.substr(Begin, End - Begin);
}

// NumberStyles allow-white characters: 0x09..0x0D and 0x20.
bool FloorIsNumberWhite(char C)
{
	return C == ' ' || (C >= '\t' && C <= '\r');
}

// uint.TryParse(s, NumberStyles.HexNumber | Integer, Invariant): returns false on overflow / bad syntax.
// Like .NET: optional leading white space, (decimal only) optional sign, at least one digit, optional
// trailing white space, and then only '\0' characters may follow.
bool FloorParseUInt32(const std::string& S, bool bHex, uint32_t& Out)
{
	size_t I = 0;
	const size_t End = S.size();
	while (I < End && FloorIsNumberWhite(S[I]))
	{
		++I;
	}
	bool bNegative = false;
	if (!bHex && I < End && (S[I] == '+' || S[I] == '-'))
	{
		bNegative = S[I] == '-';
		++I;
	}
	uint64_t Value = 0;
	bool bAnyDigit = false;
	for (; I < End; ++I)
	{
		const char C = S[I];
		uint32_t Digit = 0;
		if (C >= '0' && C <= '9')
		{
			Digit = static_cast<uint32_t>(C - '0');
		}
		else if (bHex && C >= 'a' && C <= 'f')
		{
			Digit = static_cast<uint32_t>(C - 'a') + 10u;
		}
		else if (bHex && C >= 'A' && C <= 'F')
		{
			Digit = static_cast<uint32_t>(C - 'A') + 10u;
		}
		else
		{
			break;
		}
		bAnyDigit = true;
		Value = Value * (bHex ? 16u : 10u) + Digit;
		if (Value > 0xFFFFFFFFull)
		{
			return false;
		}
	}
	if (!bAnyDigit)
	{
		return false;
	}
	while (I < End && FloorIsNumberWhite(S[I]))
	{
		++I;
	}
	for (; I < End; ++I)
	{
		if (S[I] != '\0')
		{
			return false;
		}
	}
	if (bNegative && Value != 0)
	{
		return false; // a negative number does not fit uint
	}
	Out = static_cast<uint32_t>(Value);
	return true;
}

// ---- small float32 vector helpers ----

Wire::Vec3 FloorAdd(const Wire::Vec3& A, const Wire::Vec3& B)
{
	return Wire::Vec3(A.X + B.X, A.Y + B.Y, A.Z + B.Z);
}

Wire::Vec3 FloorSub(const Wire::Vec3& A, const Wire::Vec3& B)
{
	return Wire::Vec3(A.X - B.X, A.Y - B.Y, A.Z - B.Z);
}

float FloorDivide(float Value, float Scale)
{
	return Scale != 0.0f ? Value / Scale : 0.0f;
}

} // namespace

// ===========================================================================================
// Ids
// ===========================================================================================

std::string FormatMovingFloorId(uint32_t FloorId)
{
	if (FloorId == UnassignedMovingFloorId)
	{
		return "(unassigned)";
	}
	char Buffer[16];
	std::snprintf(Buffer, sizeof(Buffer), "0x%08X", static_cast<unsigned>(FloorId));
	return Buffer;
}

std::string EncodeMovingFloorId(uint32_t FloorId)
{
	if (FloorId == UnassignedMovingFloorId)
	{
		return std::string();
	}
	char Buffer[16];
	std::snprintf(Buffer, sizeof(Buffer), "0x%08X", static_cast<unsigned>(FloorId));
	return Buffer;
}

bool TryParseMovingFloorId(const std::string& Encoded, uint32_t& OutFloorId)
{
	OutFloorId = UnassignedMovingFloorId;
	// string.IsNullOrWhiteSpace + Trim
	std::string S = FloorTrimDotNet(Encoded);
	if (S.empty())
	{
		return false;
	}
	const bool bHex = S[0] == '#' || (S.size() >= 2 && S[0] == '0' && (S[1] == 'x' || S[1] == 'X'));
	uint32_t Value = 0;
	if (bHex)
	{
		S = S.substr(S[0] == '#' ? 1 : 2);
	}
	if (!FloorParseUInt32(S, bHex, Value) || Value == UnassignedMovingFloorId)
	{
		return false;
	}
	OutFloorId = Value;
	return true;
}

float ExtractYawDegrees(const Wire::Quat& Rotation)
{
	Wire::Vec3 Forward = Wire::RotateVector(Rotation, Wire::Vec3(0.0f, 0.0f, 1.0f));
	Forward.Y = 0.0f;
	const float SqrMagnitude = Forward.X * Forward.X + Forward.Y * Forward.Y + Forward.Z * Forward.Z;
	if (SqrMagnitude < 1e-8f)
	{
		return 0.0f;
	}
	// Vector3.Normalize: divides by the magnitude when it is above 1e-5, otherwise gives zero.
	const float Magnitude = std::sqrt(SqrMagnitude);
	if (Magnitude > 1e-5f)
	{
		Forward.X /= Magnitude;
		Forward.Z /= Magnitude;
	}
	else
	{
		Forward = Wire::Vec3();
	}
	// Mathf.Atan2 is (float)Math.Atan2(double, double).
	return static_cast<float>(std::atan2(static_cast<double>(Forward.X), static_cast<double>(Forward.Z))) * FloorRad2Deg;
}

// ===========================================================================================
// Floor math
// ===========================================================================================

Wire::Vec3 MovingFloorTransformPoint(const MovingFloorPose& Floor, const Wire::Vec3& LocalPoint)
{
	const Wire::Vec3 Scaled(LocalPoint.X * Floor.Scale.X, LocalPoint.Y * Floor.Scale.Y, LocalPoint.Z * Floor.Scale.Z);
	return FloorAdd(Floor.Position, Wire::RotateVector(Floor.Rotation, Scaled));
}

Wire::Vec3 MovingFloorInverseTransformPoint(const MovingFloorPose& Floor, const Wire::Vec3& WorldPoint)
{
	const Wire::Vec3 Local = Wire::RotateVector(Wire::QuaternionInverse(Floor.Rotation), FloorSub(WorldPoint, Floor.Position));
	return Wire::Vec3(FloorDivide(Local.X, Floor.Scale.X), FloorDivide(Local.Y, Floor.Scale.Y), FloorDivide(Local.Z, Floor.Scale.Z));
}

Wire::TransformData MovingFloorLocalToWorld(const MovingFloorPose& Floor, const Wire::TransformData& Local)
{
	Wire::TransformData Result;
	Result.Position = MovingFloorTransformPoint(Floor, Local.Position);
	Result.Rotation = Wire::QuaternionMultiply(Floor.Rotation, Local.Rotation);
	return Result;
}

Wire::TransformData MovingFloorWorldToLocal(const MovingFloorPose& Floor, const Wire::TransformData& World)
{
	Wire::TransformData Result;
	Result.Position = MovingFloorInverseTransformPoint(Floor, World.Position);
	Result.Rotation = Wire::QuaternionMultiply(Wire::QuaternionInverse(Floor.Rotation), World.Rotation);
	return Result;
}

void MovingFloorCarryRig(const MovingFloorPose& Previous, const MovingFloorPose& Current, Wire::TransformData& InOutRig)
{
	const Wire::Quat DeltaRotation = Wire::QuaternionMultiply(Current.Rotation, Wire::QuaternionInverse(Previous.Rotation));
	const Wire::Vec3 RigOffset = FloorSub(InOutRig.Position, Previous.Position);
	InOutRig.Position = FloorAdd(Current.Position, Wire::RotateVector(DeltaRotation, RigOffset));
	InOutRig.Rotation = Wire::QuaternionMultiply(DeltaRotation, InOutRig.Rotation);
}

// ===========================================================================================
// Sender side
// ===========================================================================================

uint8_t BuildLocalPoseFlags(const LocalPoseSource& Source, bool bOnMovingFloor)
{
	if (Source.bStealth)
	{
		return Wire::PoseFlags::IsStealth;
	}
	uint8_t Flags = Wire::PoseFlags::Empty;
	if (Source.bHasHead)
	{
		Flags = static_cast<uint8_t>(Flags | Wire::PoseFlags::HeadValid);
	}
	if (Source.bHasHead && Source.bRightValid)
	{
		Flags = static_cast<uint8_t>(Flags | Wire::PoseFlags::RightValid);
	}
	if (Source.bHasHead && Source.bLeftValid)
	{
		Flags = static_cast<uint8_t>(Flags | Wire::PoseFlags::LeftValid);
	}
	Flags = static_cast<uint8_t>(Flags | Wire::PoseFlags::PhysicalValid);
	if (Source.bHasHead && !Source.Virtuals.empty())
	{
		Flags = static_cast<uint8_t>(Flags | Wire::PoseFlags::VirtualsValid);
	}
	if (bOnMovingFloor)
	{
		Flags = static_cast<uint8_t>(Flags | Wire::PoseFlags::MovingFloorLocal);
	}
	return Flags;
}

bool BuildLocalPoseForSend(const LocalPoseSource& Source, const MovingFloorPose* LocalFloor, Wire::ClientTransformData& Out)
{
	const bool bOnFloor = LocalFloor != nullptr;
	Out.Flags = BuildLocalPoseFlags(Source, bOnFloor);
	Out.Head = Wire::TransformData();
	Out.RightHand = Wire::TransformData();
	Out.LeftHand = Wire::TransformData();
	Out.Virtuals.clear();
	Out.Physical = Source.Physical;
	Out.XrOriginDeltaPosition = Source.XrOriginDeltaPosition;
	Out.XrOriginDeltaYaw = Source.XrOriginDeltaYaw;
	if (Source.bStealth)
	{
		return false;
	}

	// FillFromTransform: a missing part is zero / identity and never floor localised.
	auto Fill = [LocalFloor](bool bPresent, const Wire::TransformData& World) {
		if (!bPresent)
		{
			return Wire::TransformData();
		}
		return LocalFloor != nullptr ? MovingFloorWorldToLocal(*LocalFloor, World) : World;
	};
	Out.Head = Fill(Source.bHasHead, Source.Head);
	Out.RightHand = Fill(Source.bHasHead && Source.bRightValid, Source.RightHand);
	Out.LeftHand = Fill(Source.bHasHead && Source.bLeftValid, Source.LeftHand);
	Out.Virtuals.reserve(Source.Virtuals.size());
	for (const LocalPoseSource::VirtualSlot& Slot : Source.Virtuals)
	{
		Out.Virtuals.push_back(Fill(Slot.bPresent, Slot.World));
	}
	return true;
}

// ===========================================================================================
// Registry
// ===========================================================================================

MovingFloorRegistry::MovingFloorRegistry(WarnCallback InWarn) : Warn(std::move(InWarn)) {}

bool MovingFloorRegistry::Resolve(uint32_t FloorId, MovingFloorPose& OutPose) const
{
	const std::map<uint32_t, Entry>::const_iterator It = Floors.find(FloorId);
	if (It == Floors.end() || !It->second.Resolver)
	{
		return false;
	}
	MovingFloorPose Pose;
	if (!It->second.Resolver(Pose))
	{
		return false;
	}
	OutPose = Pose;
	return true;
}

bool MovingFloorRegistry::RegisterFloor(uint32_t FloorId, const void* OwnerToken, MovingFloorPoseResolver Resolver)
{
	if (FloorId == UnassignedMovingFloorId || OwnerToken == nullptr || !Resolver)
	{
		return false;
	}
	// `floor == null` in Unity: a floor that is already gone cannot be registered.
	{
		MovingFloorPose Probe;
		if (!Resolver(Probe))
		{
			return false;
		}
	}

	// Reject duplicate registration with a different owner so the second component's unregister cannot
	// remove the still needed first one. Re-registration with the same owner is idempotent.
	const std::map<uint32_t, Entry>::const_iterator Existing = Floors.find(FloorId);
	if (Existing != Floors.end() && Existing->second.Owner != OwnerToken)
	{
		MovingFloorPose Probe;
		if (Resolve(FloorId, Probe))
		{
			if (Warn)
			{
				Warn("[NetSync] Moving floor id '" + FormatMovingFloorId(FloorId) +
					"' is already registered to a different Transform. Ignoring duplicate registration.");
			}
			return false;
		}
	}

	Entry NewEntry;
	NewEntry.Owner = OwnerToken;
	NewEntry.Resolver = std::move(Resolver);
	Floors[FloorId] = std::move(NewEntry);
	for (std::set<std::pair<int, uint32_t>>::iterator It = MissingWarnings.begin(); It != MissingWarnings.end();)
	{
		It = It->second == FloorId ? MissingWarnings.erase(It) : std::next(It);
	}
	return true;
}

void MovingFloorRegistry::UnregisterFloor(uint32_t FloorId)
{
	if (FloorId == UnassignedMovingFloorId)
	{
		return;
	}
	Floors.erase(FloorId);
}

bool MovingFloorRegistry::IsFloorRegistered(uint32_t FloorId) const
{
	MovingFloorPose Probe;
	return Resolve(FloorId, Probe);
}

bool MovingFloorRegistry::BoardLocal(uint32_t FloorId)
{
	if (FloorId == UnassignedMovingFloorId)
	{
		return false;
	}
	if (!IsFloorRegistered(FloorId))
	{
		return false;
	}
	LocalId = FloorId;
	return true;
}

void MovingFloorRegistry::LeaveLocal()
{
	LocalId = UnassignedMovingFloorId;
}

bool MovingFloorRegistry::TryGetLocalFloor(MovingFloorPose& OutPose) const
{
	if (LocalId == UnassignedMovingFloorId)
	{
		return false;
	}
	return Resolve(LocalId, OutPose);
}

void MovingFloorRegistry::SetClientFloorId(int ClientNo, const std::optional<std::string>& EncodedFloorId)
{
	if (ClientNo <= 0)
	{
		return;
	}
	RemoveWarningKeysForClient(ClientNo);
	if (!EncodedFloorId.has_value() || EncodedFloorId->empty())
	{
		ClientFloorIds.erase(ClientNo);
		return;
	}
	uint32_t FloorId = UnassignedMovingFloorId;
	if (!TryParseMovingFloorId(*EncodedFloorId, FloorId))
	{
		ClientFloorIds.erase(ClientNo);
		if (Warn)
		{
			Warn("[NetSync] Ignoring invalid moving floor id '" + *EncodedFloorId + "' for client#" + std::to_string(ClientNo) + ".");
		}
		return;
	}
	ClientFloorIds[ClientNo] = FloorId;
}

void MovingFloorRegistry::RemoveClient(int ClientNo)
{
	ClientFloorIds.erase(ClientNo);
	RemoveWarningKeysForClient(ClientNo);
}

uint32_t MovingFloorRegistry::GetClientFloorId(int ClientNo) const
{
	const std::map<int, uint32_t>::const_iterator It = ClientFloorIds.find(ClientNo);
	return It != ClientFloorIds.end() ? It->second : UnassignedMovingFloorId;
}

bool MovingFloorRegistry::TryGetFloorForClient(int ClientNo, bool bWarnIfMissingId, MovingFloorPose& OutPose)
{
	const std::map<int, uint32_t>::const_iterator It = ClientFloorIds.find(ClientNo);
	if (It == ClientFloorIds.end() || It->second == UnassignedMovingFloorId)
	{
		if (bWarnIfMissingId)
		{
			WarnOnce(ClientNo, UnassignedMovingFloorId,
				"[NetSync] Moving-floor-local pose received for client#" + std::to_string(ClientNo) + ", but " +
					MovingFloorClientVariableName +
					" is missing. Holding the last applied avatar pose until the floor id is received.");
		}
		return false;
	}

	const uint32_t FloorId = It->second;
	if (Resolve(FloorId, OutPose))
	{
		return true;
	}
	WarnOnce(ClientNo, FloorId,
		"[NetSync] Moving floor '" + FormatMovingFloorId(FloorId) + "' for client#" + std::to_string(ClientNo) +
			" is not registered. Holding the last applied avatar pose until it is registered.");
	return false;
}

void MovingFloorRegistry::ClearClientStates(bool bClearLocal)
{
	ClientFloorIds.clear();
	MissingWarnings.clear();
	if (bClearLocal)
	{
		LocalId = UnassignedMovingFloorId;
	}
}

void MovingFloorRegistry::WarnOnce(int ClientNo, uint32_t FloorId, const std::string& Message)
{
	if (MissingWarnings.insert(std::make_pair(ClientNo, FloorId)).second && Warn)
	{
		Warn(Message);
	}
}

void MovingFloorRegistry::RemoveWarningKeysForClient(int ClientNo)
{
	for (std::set<std::pair<int, uint32_t>>::iterator It = MissingWarnings.begin(); It != MissingWarnings.end();)
	{
		It = It->first == ClientNo ? MissingWarnings.erase(It) : std::next(It);
	}
}

} // namespace Core
} // namespace StylyNetSync
