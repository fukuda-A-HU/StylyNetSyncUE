// NetSyncMovingFloor.h
// Part of the STYLY-NetSync Unreal Engine port.
//
// Ported from STYLY-NetSync (Apache-2.0), modified: Unity Transform removed, everything below works on
// plain structs in Unity space (meters, Y-up, left-handed). Sources:
//   MovingFloorManager.cs       floor id formatting / parsing, per-client floor id table, local boarding,
//                               warn-once handling of unresolved floors, ExtractYawDegrees
//   NetSyncAvatar.cs            GetTransformData / FillFromTransform / BuildPoseFlags (sender side
//                               floor localisation), reduced to the pure math
//   NetSyncTransformApplier.cs  ApplyBinding (receiver side floor re-projection), see NetSyncSmoothing.h
//   NetSyncMovingFloor.cs       UpdateLocalXRRigRootPose (carrying the rig by the per-frame floor delta)
// Original: https://github.com/styly-dev/STYLY-NetSync (commit f9ec825, protocol v8).
//
// Engine independent (std only, no exceptions / RTTI). Game thread only (nothing here is thread safe).
//
// ============================================================================================
// HOW A MOVING FLOOR WORKS (protocol v5+, unchanged in v8)
// ============================================================================================
//   * A moving floor is any scene-stable object that every client knows under the same non-zero
//     32-bit id. The id is NOT part of the pose packet: the system client variable
//     "@system:movingFloor" carries it as text ("0x0000ABCD"; "" = not on a floor).
//   * While boarded, the sender transmits head / hands / virtuals in the floor's local space and sets
//     PoseFlags::MovingFloorLocal. The physical slot then carries the real physical HMD pose (position
//     in the rig, yaw only) instead of the XR origin delta.
//   * A receiver looks up the sender's floor id (from the variable), resolves it to its OWN copy of
//     the floor and projects the floor-local poses through that floor's current pose. While the id or
//     the floor is unknown it keeps the last applied pose (does not show floor-local values as world).
//
// HOW THE FLOOR POSE REACHES THE CORE (design decision)
//   The core keeps a registry  floor id -> resolver callback  (MovingFloorRegistry). The resolver is a
//   function the UE layer provides that writes the floor's CURRENT world pose (Unity space) and returns
//   false once the floor object is gone. It is called on demand on the game thread, i.e. at the moment
//   a pose is sent, a remote avatar is ticked, or ReapplyLatestMovingFloor runs.
//   Why a callback instead of a pose table pushed every frame:
//     1. Unity resolves the floor Transform at use time. ReapplyLatestMovingFloor (LateUpdate, after
//        user code moved the floor in the same frame) must see the post-motion pose; a table pushed at
//        Tick time would be one stale step behind unless the layer pushes a second time.
//     2. The registry keeps Unity's semantics bit for bit: BoardLocal fails for an unregistered or
//        destroyed floor, duplicate registration with another owner is rejected, unresolved floors warn
//        once per (client, floor).
//     3. No per-frame copying of every floor pose, floors that nobody rides cost nothing.
//   The UE layer converts: resolver writes  UE actor transform -> Unity space (Position in meters,
//   Rotation, Scale).
//
// Typical use (through NetSyncClientCore, which owns a MovingFloorRegistry):
//   Core.RegisterMovingFloor(Id, this, [Actor](MovingFloorPose& Out) { ...fill from actor...; return true; });
//   Core.BoardLocalAvatarOnMovingFloor(Id);                 // sets @system:movingFloor
//   every frame:   Core.UpdateLocalPoseFromWorld(Source, Now);   // floor localisation is automatic
//   remote avatar: MovingFloorPose Floor;
//                  const bool bHaveFloor = Interp.IsMovingFloorLocal() &&
//                                          Core.TryGetMovingFloorForClient(ClientNo, true, Floor);
//                  Interp.Tick(Dt, Now, bHaveFloor ? &Floor : nullptr);
//                  ... later in the frame (after floors moved): if (bHaveFloor && Core.TryGet...) Interp.ReapplyLatestMovingFloor(Floor);

#pragma once

#include "NetSyncWire.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace StylyNetSync
{
namespace Core
{

// ---------------------------------------------------------------------------------------------
// Names and ids
// ---------------------------------------------------------------------------------------------

// NetSyncManager.PrefixForSystem. Variables / RPCs with this prefix are used by the framework itself.
constexpr char SystemVariablePrefix[] = "@system:";
// MovingFloorManager.ClientVariableName.
constexpr char MovingFloorClientVariableName[] = "@system:movingFloor";
// MovingFloorManager.UnassignedFloorId.
constexpr uint32_t UnassignedMovingFloorId = 0u;

// MovingFloorManager.FormatFloorId: "(unassigned)" for 0, otherwise "0x" + 8 upper case hex digits.
std::string FormatMovingFloorId(uint32_t FloorId);
// MovingFloorManager.EncodeFloorId: "" for 0, otherwise "0x" + 8 upper case hex digits. This is the value
// of the @system:movingFloor variable.
std::string EncodeMovingFloorId(uint32_t FloorId);
// MovingFloorManager.TryParseFloorId, including its .NET specifics: the string is Trim()med (Unicode
// white space), "0x" / "0X" / "#" select hexadecimal (NumberStyles.HexNumber: ASCII white space allowed
// around the digits, no sign), otherwise a decimal integer with optional sign (NumberStyles.Integer).
// Values that do not fit 32 bits and the value 0 are rejected. OutFloorId is 0 on failure.
bool TryParseMovingFloorId(const std::string& Encoded, uint32_t& OutFloorId);

// MovingFloorManager.ExtractYawDegrees: yaw around world up from the projected forward vector (0 when
// the rotation looks straight up / down).
float ExtractYawDegrees(const Wire::Quat& Rotation);

// ---------------------------------------------------------------------------------------------
// Floor pose and the math through it (Unity Transform.TransformPoint & co)
// ---------------------------------------------------------------------------------------------

// A floor's world pose. Scale is the lossy scale: Unity's TransformPoint / InverseTransformPoint include
// it, rotations do not. Leave it at (1, 1, 1) for unscaled floors.
struct MovingFloorPose
{
	Wire::Vec3 Position;
	Wire::Quat Rotation;
	Wire::Vec3 Scale = Wire::Vec3(1.0f, 1.0f, 1.0f);

	MovingFloorPose() = default;
	MovingFloorPose(const Wire::Vec3& InPosition, const Wire::Quat& InRotation) : Position(InPosition), Rotation(InRotation) {}
};

// Transform.TransformPoint:  Position + Rotation * (Scale * Point).
Wire::Vec3 MovingFloorTransformPoint(const MovingFloorPose& Floor, const Wire::Vec3& LocalPoint);
// Transform.InverseTransformPoint:  (Rotation^-1 * (WorldPoint - Position)) / Scale.
Wire::Vec3 MovingFloorInverseTransformPoint(const MovingFloorPose& Floor, const Wire::Vec3& WorldPoint);
// Receiver side (NetSyncTransformApplier.ApplyBinding): position = TransformPoint, rotation = floor * local.
Wire::TransformData MovingFloorLocalToWorld(const MovingFloorPose& Floor, const Wire::TransformData& Local);
// Sender side (NetSyncAvatar.FillFromTransform): position = InverseTransformPoint, rotation = floor^-1 * world.
Wire::TransformData MovingFloorWorldToLocal(const MovingFloorPose& Floor, const Wire::TransformData& World);
// NetSyncMovingFloor.UpdateLocalXRRigRootPose: carries the rig by the floor's motion between two frames
// (delta = Current.Rotation * Previous.Rotation^-1; rig position = Current.Position + delta * (Rig -
// Previous.Position); rig rotation = delta * rig rotation). User driven rig motion in between is kept.
void MovingFloorCarryRig(const MovingFloorPose& Previous, const MovingFloorPose& Current, Wire::TransformData& InOutRig);

// ---------------------------------------------------------------------------------------------
// Sender side: world pose -> wire pose (NetSyncAvatar.GetTransformData reduced to pure math)
// ---------------------------------------------------------------------------------------------

// What the UE layer reads from the local avatar every frame, all in Unity space.
struct LocalPoseSource
{
	// Stealth: the packet carries only the IsStealth flag (Unity BuildPoseFlags).
	bool bStealth = false;
	// The head transform exists (HeadValid). Hands and virtuals are only valid together with a head.
	bool bHasHead = true;
	bool bRightValid = false;
	bool bLeftValid = false;

	// World poses. Parts that are not valid / present are sent as zero position, identity rotation
	// (and are NOT floor localised), exactly like FillFromTransform with a null Transform.
	Wire::TransformData Head;
	Wire::TransformData RightHand;
	Wire::TransformData LeftHand;
	struct VirtualSlot
	{
		bool bPresent = true;
		Wire::TransformData World;
	};
	// One entry per configured virtual transform; VirtualsValid is set when there is at least one.
	std::vector<VirtualSlot> Virtuals;

	// NetSyncAvatar.PhysicalPosition / PhysicalRotation: the real world HMD pose relative to the XR rig.
	// Sent in the physical slot ONLY while on a moving floor (position 1 cm resolution, yaw only).
	Wire::TransformData Physical;
	// NetSyncManager.ComputeXrOriginDelta (Wire::ComputeXrOriginDelta). Sent in the physical slot when NOT on
	// a moving floor.
	Wire::Vec3 XrOriginDeltaPosition;
	float XrOriginDeltaYaw = 0.0f;
};

// NetSyncAvatar.BuildPoseFlags: IsStealth alone for stealth; otherwise HeadValid (bHasHead), RightValid /
// LeftValid (bHasHead && hand valid), PhysicalValid (always), VirtualsValid (bHasHead && at least one
// virtual slot) and MovingFloorLocal when bOnMovingFloor.
uint8_t BuildLocalPoseFlags(const LocalPoseSource& Source, bool bOnMovingFloor);

// NetSyncAvatar.GetTransformData: builds the pose that Wire::SerializeClientPose / NetSyncClientCore::
// UpdateLocalPose expects. LocalFloor == nullptr sends world space poses; otherwise head / hands /
// virtuals are expressed in the floor's local space and MovingFloorLocal is set (Unity: the floor comes
// from TryGetLocalMovingFloor, which is false when the local floor id is set but the floor object is
// gone, so the pose then goes out in world space). DeviceId and PoseSeq are NOT filled (the core does).
// Returns false only for a stealth source (Out is then flags-only).
bool BuildLocalPoseForSend(const LocalPoseSource& Source, const MovingFloorPose* LocalFloor, Wire::ClientTransformData& Out);

// ---------------------------------------------------------------------------------------------
// Registry: MovingFloorManager without the Transform
// ---------------------------------------------------------------------------------------------

// Writes the floor's current world pose and returns true, or returns false when the floor no longer
// exists (Unity: the Transform was destroyed). Game thread only.
using MovingFloorPoseResolver = std::function<bool(MovingFloorPose& OutPose)>;

class MovingFloorRegistry
{
public:
	using WarnCallback = std::function<void(const std::string& Message)>;

	// Warnings use the Unity message texts (Debug.LogWarning). May be empty.
	explicit MovingFloorRegistry(WarnCallback InWarn = WarnCallback());

	void SetWarnCallback(WarnCallback InWarn) { Warn = std::move(InWarn); }

	// MovingFloorManager.RegisterFloor. OwnerToken identifies the registering object (Unity: the
	// Transform): registering the same id again with the SAME token replaces the resolver (idempotent),
	// with a DIFFERENT token while the first floor still resolves is rejected with a warning. False for
	// id 0, a null token, an empty resolver or a resolver that already reports the floor as gone
	// (Unity: `floor == null`).
	bool RegisterFloor(uint32_t FloorId, const void* OwnerToken, MovingFloorPoseResolver Resolver);
	// MovingFloorManager.UnregisterFloor (no-op for id 0). Does not touch the local boarding state; use
	// NetSyncClientCore::UnregisterMovingFloor for the Unity NetSyncManager behaviour.
	void UnregisterFloor(uint32_t FloorId);
	// True when the id is registered and its floor still resolves.
	bool IsFloorRegistered(uint32_t FloorId) const;

	// MovingFloorManager.BoardLocal: false for id 0 or an unregistered / destroyed floor.
	bool BoardLocal(uint32_t FloorId);
	void LeaveLocal();
	uint32_t LocalFloorId() const { return LocalId; }
	bool HasLocalFloor() const { return LocalId != UnassignedMovingFloorId; }
	// MovingFloorManager.TryGetLocalFloor: false when off floor or the local floor object is gone.
	bool TryGetLocalFloor(MovingFloorPose& OutPose) const;

	// MovingFloorManager.SetClientFloorId with the raw variable value: null / "" removes the entry, an
	// unparsable id removes it with a warning. ClientNo <= 0 is ignored. Resets the warn-once state of
	// the client.
	void SetClientFloorId(int ClientNo, const std::optional<std::string>& EncodedFloorId);
	void RemoveClient(int ClientNo);
	// 0 when the client is not known to be on a floor.
	uint32_t GetClientFloorId(int ClientNo) const;
	// MovingFloorManager.TryGetFloorForClient. False (with one warning per client / floor when
	// bWarnIfMissingId) while the client has no floor id or its floor is not registered / gone.
	bool TryGetFloorForClient(int ClientNo, bool bWarnIfMissingId, MovingFloorPose& OutPose);
	// MovingFloorManager.ClearClientStates: forgets all client floor ids and warnings; the local boarding
	// too when bClearLocal.
	void ClearClientStates(bool bClearLocal);

private:
	struct Entry
	{
		const void* Owner = nullptr;
		MovingFloorPoseResolver Resolver;
	};

	bool Resolve(uint32_t FloorId, MovingFloorPose& OutPose) const;
	void WarnOnce(int ClientNo, uint32_t FloorId, const std::string& Message);
	void RemoveWarningKeysForClient(int ClientNo);

	WarnCallback Warn;
	std::map<uint32_t, Entry> Floors;
	std::map<int, uint32_t> ClientFloorIds;
	std::set<std::pair<int, uint32_t>> MissingWarnings;
	uint32_t LocalId = UnassignedMovingFloorId;
};

} // namespace Core
} // namespace StylyNetSync
