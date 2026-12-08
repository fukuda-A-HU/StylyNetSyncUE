// NetSyncSmoothing.cpp
// Ported from STYLY-NetSync NetSyncSmoothing.cs / NetSyncTransformApplier.cs (Apache-2.0),
// modified: see NetSyncSmoothing.h.

#include "NetSyncSmoothing.h"

#include <algorithm>
#include <cmath>

namespace StylyNetSync
{
namespace Core
{
namespace
{
constexpr float SmoothKEpsilon = 0.000001f;
constexpr float SmoothRad2Deg = 57.29578f;
// Unity's native Slerp switches to a normalized lerp below this angle cosine.
constexpr float SmoothSlerpLinearThreshold = 0.95f;

double SmoothClampDouble(double X, double Min, double Max)
{
	return X < Min ? Min : (X > Max ? Max : X);
}
} // namespace

// ---------------------------------------------------------------------------
// SmoothMath
// ---------------------------------------------------------------------------

namespace SmoothMath
{

float Clamp01(float Value)
{
	return Value < 0.0f ? 0.0f : (Value > 1.0f ? 1.0f : Value);
}

float Lerp(float A, float B, float T)
{
	return A + (B - A) * Clamp01(T);
}

Wire::Vec3 Vec3LerpUnclamped(const Wire::Vec3& A, const Wire::Vec3& B, float T)
{
	return Wire::Vec3(A.X + (B.X - A.X) * T, A.Y + (B.Y - A.Y) * T, A.Z + (B.Z - A.Z) * T);
}

Wire::Vec3 Vec3Lerp(const Wire::Vec3& A, const Wire::Vec3& B, float T)
{
	return Vec3LerpUnclamped(A, B, Clamp01(T));
}

float Vec3Distance(const Wire::Vec3& A, const Wire::Vec3& B)
{
	const float Dx = A.X - B.X;
	const float Dy = A.Y - B.Y;
	const float Dz = A.Z - B.Z;
	return std::sqrt(Dx * Dx + Dy * Dy + Dz * Dz);
}

float QuatDot(const Wire::Quat& A, const Wire::Quat& B)
{
	return A.X * B.X + A.Y * B.Y + A.Z * B.Z + A.W * B.W;
}

float QuatAngleDegrees(const Wire::Quat& A, const Wire::Quat& B)
{
	const float Dot = (std::min)(std::fabs(QuatDot(A, B)), 1.0f);
	return Dot > 1.0f - SmoothKEpsilon ? 0.0f : std::acos(Dot) * 2.0f * SmoothRad2Deg;
}

Wire::Quat QuatNormalize(const Wire::Quat& Q)
{
	return Wire::NormalizeQuaternionSafe(Q);
}

Wire::Quat QuatSlerpUnclamped(const Wire::Quat& A, const Wire::Quat& B, float T)
{
	float Dot = QuatDot(A, B);
	Wire::Quat Target = B;
	if (Dot < 0.0f)
	{
		Dot = -Dot;
		Target = Wire::Quat(-B.X, -B.Y, -B.Z, -B.W);
	}
	if (Dot < SmoothSlerpLinearThreshold)
	{
		const float Angle = std::acos(Dot);
		const float SinDiv = 1.0f / std::sin(Angle);
		const float SinAt = std::sin(Angle * T);
		const float SinAOmT = std::sin(Angle * (1.0f - T));
		return Wire::Quat((A.X * SinAOmT + Target.X * SinAt) * SinDiv, (A.Y * SinAOmT + Target.Y * SinAt) * SinDiv,
		                  (A.Z * SinAOmT + Target.Z * SinAt) * SinDiv, (A.W * SinAOmT + Target.W * SinAt) * SinDiv);
	}
	// Nearly parallel: normalized lerp.
	const float Inv = 1.0f - T;
	return QuatNormalize(Wire::Quat(A.X * Inv + Target.X * T, A.Y * Inv + Target.Y * T, A.Z * Inv + Target.Z * T,
	                                A.W * Inv + Target.W * T));
}

Wire::Quat QuatSlerp(const Wire::Quat& A, const Wire::Quat& B, float T)
{
	return QuatSlerpUnclamped(A, B, Clamp01(T));
}

} // namespace SmoothMath

// ---------------------------------------------------------------------------
// EwmaMeanStd
// ---------------------------------------------------------------------------

EwmaMeanStd::EwmaMeanStd(double TauSeconds) : Tau((std::max)(1e-6, TauSeconds)) {}

double EwmaMeanStd::StdDev() const
{
	return std::sqrt((std::max)(0.0, MeanSq - MeanValue * MeanValue));
}

void EwmaMeanStd::Reset()
{
	InitializedFlag = false;
	MeanValue = 0.0;
	MeanSq = 0.0;
}

void EwmaMeanStd::AddSample(double X, double DtSeconds)
{
	DtSeconds = (std::max)(0.0, DtSeconds);
	if (!InitializedFlag)
	{
		InitializedFlag = true;
		MeanValue = X;
		MeanSq = X * X;
		return;
	}
	const double Alpha = 1.0 - std::exp(-DtSeconds / Tau);
	MeanValue = MeanValue + Alpha * (X - MeanValue);
	MeanSq = MeanSq + Alpha * (X * X - MeanSq);
}

// ---------------------------------------------------------------------------
// NetSyncTimeEstimator
// ---------------------------------------------------------------------------

NetSyncTimeEstimator::NetSyncTimeEstimator(double TauSeconds) : OffsetStats(TauSeconds) {}

void NetSyncTimeEstimator::Reset()
{
	OffsetStats.Reset();
	HasLast = false;
	LastLocalReceiveTime = 0.0;
}

void NetSyncTimeEstimator::OnRoomBroadcast(double ServerBroadcastTime, double LocalReceiveTime)
{
	const double Offset = LocalReceiveTime - ServerBroadcastTime;
	double Dt = 0.0;
	if (HasLast)
	{
		Dt = LocalReceiveTime - LastLocalReceiveTime;
		if (Dt < 0.0)
		{
			Dt = 0.0;
		}
	}
	OffsetStats.AddSample(Offset, Dt);
	LastLocalReceiveTime = LocalReceiveTime;
	HasLast = true;
}

double NetSyncTimeEstimator::EstimateServerNow(double LocalNow) const
{
	if (!OffsetStats.Initialized())
	{
		return LocalNow;
	}
	return LocalNow - OffsetStats.Mean();
}

double NetSyncTimeEstimator::ComputeDynamicBufferMultiplier(double SendIntervalSeconds, double BaseMultiplier,
                                                            bool DynamicEnabled, double Tolerance, double MinMultiplier,
                                                            double MaxMultiplier) const
{
	BaseMultiplier = (std::max)(1.0, BaseMultiplier);
	if (!DynamicEnabled || !OffsetStats.Initialized())
	{
		return SmoothClampDouble(BaseMultiplier, MinMultiplier, MaxMultiplier);
	}
	const double Jitter = OffsetJitterStdSeconds();
	const double Multiples = (SendIntervalSeconds + Jitter) / (std::max)(1e-6, SendIntervalSeconds);
	const double Dynamic = Multiples + Tolerance;
	const double Chosen = (std::max)(BaseMultiplier, Dynamic);
	return SmoothClampDouble(Chosen, MinMultiplier, MaxMultiplier);
}

// ---------------------------------------------------------------------------
// SendIntervalEstimator
// ---------------------------------------------------------------------------

SendIntervalEstimator::SendIntervalEstimator(double TauSeconds) : DtStats(TauSeconds) {}

void SendIntervalEstimator::Reset()
{
	DtStats.Reset();
	HasLast = false;
	LastPoseTime = 0.0;
}

void SendIntervalEstimator::OnPoseTime(double PoseTime)
{
	if (HasLast)
	{
		const double Dt = PoseTime - LastPoseTime;
		if (Dt > 1e-6 && Dt < 1.0)
		{
			DtStats.AddSample(Dt, Dt);
		}
	}
	LastPoseTime = PoseTime;
	HasLast = true;
}

double SendIntervalEstimator::EstimatedIntervalSeconds(double Fallback) const
{
	if (!DtStats.Initialized())
	{
		return Fallback;
	}
	return (std::max)(1e-4, DtStats.Mean());
}

// ---------------------------------------------------------------------------
// SequenceUtil / RelayAgeEnvelope
// ---------------------------------------------------------------------------

bool SequenceUtil::IsNewer(uint16_t A, uint16_t B)
{
	return A != B && static_cast<uint16_t>(A - B) < 0x8000;
}

namespace
{
// Ignore pathological ages (e.g. first broadcast after a receive stall).
constexpr double RelayAgeMaxAgeSeconds = 0.5;
// Shrink 50 ms per second once the relay wait improves; rises are instant.
constexpr double RelayAgeDecayPerSecond = 0.05;
} // namespace

void RelayAgeEnvelope::Reset()
{
	Has = false;
	Envelope = 0.0;
	LastSampleTime = 0.0;
}

void RelayAgeEnvelope::AddSample(double AgeSeconds, double LocalNow)
{
	if (std::isnan(AgeSeconds))
	{
		return;
	}
	if (AgeSeconds < 0.0)
	{
		AgeSeconds = 0.0;
	}
	if (AgeSeconds > RelayAgeMaxAgeSeconds)
	{
		AgeSeconds = RelayAgeMaxAgeSeconds;
	}
	Envelope = (std::max)(Decayed(LocalNow), AgeSeconds);
	LastSampleTime = LocalNow;
	Has = true;
}

double RelayAgeEnvelope::Current(double LocalNow) const
{
	return Decayed(LocalNow);
}

double RelayAgeEnvelope::Decayed(double LocalNow) const
{
	if (!Has)
	{
		return 0.0;
	}
	const double Dt = LocalNow - LastSampleTime;
	if (Dt <= 0.0)
	{
		return Envelope;
	}
	const double Remaining = Envelope - Dt * RelayAgeDecayPerSecond;
	return Remaining > 0.0 ? Remaining : 0.0;
}

// ---------------------------------------------------------------------------
// PoseSnapshotBuffer
// ---------------------------------------------------------------------------

PoseSnapshotBuffer::PoseSnapshotBuffer(int Capacity) : Items(static_cast<size_t>(Capacity < 2 ? 2 : Capacity)) {}

bool PoseSnapshotBuffer::SequenceLE(uint16_t A, uint16_t B)
{
	return A == B || static_cast<uint16_t>(A - B) >= 0x8000;
}

bool PoseSnapshotBuffer::Add(const PoseSnapshot& Snap)
{
	if (CountValue > 0)
	{
		const PoseSnapshot& Last = Items[static_cast<size_t>(CountValue - 1)];
		if (Snap.Seq != 0 && Last.Seq != 0)
		{
			if (SequenceLE(Snap.Seq, Last.Seq))
			{
				return false;
			}
		}
		else if (Snap.Time <= Last.Time)
		{
			return false;
		}
	}

	if (static_cast<size_t>(CountValue) < Items.size())
	{
		Items[static_cast<size_t>(CountValue++)] = Snap;
	}
	else
	{
		for (size_t Index = 1; Index < Items.size(); ++Index)
		{
			Items[Index - 1] = Items[Index];
		}
		Items[Items.size() - 1] = Snap;
	}
	return true;
}

bool PoseSnapshotBuffer::TryGetBracket(double RenderTime, int& FromIdx, int& ToIdx, double& T) const
{
	FromIdx = -1;
	ToIdx = -1;
	T = 0.0;

	if (CountValue == 0)
	{
		return false;
	}
	if (CountValue == 1)
	{
		FromIdx = 0;
		ToIdx = 0;
		return true;
	}
	if (RenderTime <= Items[0].Time)
	{
		FromIdx = 0;
		ToIdx = 0;
		return true;
	}
	if (RenderTime >= Items[static_cast<size_t>(CountValue - 1)].Time)
	{
		FromIdx = (std::max)(0, CountValue - 2);
		ToIdx = CountValue - 1;
		T = 1.0;
		return true;
	}
	for (int Index = 0; Index < CountValue - 1; ++Index)
	{
		const PoseSnapshot& A = Items[static_cast<size_t>(Index)];
		const PoseSnapshot& B = Items[static_cast<size_t>(Index + 1)];
		if (RenderTime >= A.Time && RenderTime <= B.Time)
		{
			FromIdx = Index;
			ToIdx = Index + 1;
			const double Dt = B.Time - A.Time;
			T = Dt > 1e-9 ? (RenderTime - A.Time) / Dt : 0.0;
			return true;
		}
	}
	FromIdx = CountValue - 1;
	ToIdx = CountValue - 1;
	return true;
}

// ---------------------------------------------------------------------------
// Settings
// ---------------------------------------------------------------------------

void PoseChannelSettings::SetSpeedForTauMin(float Value)
{
	SpeedForTauMinValue = (std::max)(0.001f, Value);
}

void PoseChannelSettings::SetAngularSpeedForTauMin(float Value)
{
	AngularSpeedForTauMinValue = (std::max)(0.001f, Value);
}

NetSyncSmoothingSettings::NetSyncSmoothingSettings()
{
	Physical.MaxExtrapolationSeconds = 0.08;
	Physical.TauMinSeconds = 0.02f;
	Physical.TauMaxSeconds = 0.06f;

	Head.MaxExtrapolationSeconds = 0.08;
	Head.TauMinSeconds = 0.02f;
	Head.TauMaxSeconds = 0.05f;

	Right.MaxExtrapolationSeconds = 0.08;
	Right.TauMinSeconds = 0.01f;
	Right.TauMaxSeconds = 0.03f;

	Left.MaxExtrapolationSeconds = 0.08;
	Left.TauMinSeconds = 0.01f;
	Left.TauMaxSeconds = 0.03f;

	Virtual.MaxExtrapolationSeconds = 0.08;
	Virtual.TauMinSeconds = 0.05f;
	Virtual.TauMaxSeconds = 0.12f;
}

// ---------------------------------------------------------------------------
// PoseChannel
// ---------------------------------------------------------------------------

PoseChannel::PoseChannel(const PoseChannelSettings& InSettings, int Capacity) : Buffer(Capacity), Settings(InSettings) {}

void PoseChannel::Clear()
{
	Buffer.Clear();
	HasCurrentFlag = false;
}

void PoseChannel::AddSnapshot(double PoseTime, uint16_t Seq, const PoseSampleData& Pose)
{
	PoseSampleData Normalized = Pose;
	if (Normalized.Rotation.W == 0.0f && Normalized.Rotation.X == 0.0f && Normalized.Rotation.Y == 0.0f &&
	    Normalized.Rotation.Z == 0.0f)
	{
		Normalized.Rotation = Wire::Quat();
	}
	else
	{
		Normalized.Rotation = SmoothMath::QuatNormalize(Normalized.Rotation);
	}

	const PoseSnapshot Snap(PoseTime, Seq, Normalized);

	if (Buffer.Count() > 0)
	{
		const PoseSnapshot& Last = Buffer.Newest();
		const double Dt = Snap.Time - Last.Time;
		if (Dt > 1e-6)
		{
			const float Dist = SmoothMath::Vec3Distance(Last.Pose.Position, Snap.Pose.Position);
			const float Ang = SmoothMath::QuatAngleDegrees(Last.Pose.Rotation, Snap.Pose.Rotation);
			const float Speed = Dist / static_cast<float>(Dt);
			const float AngSpeed = Ang / static_cast<float>(Dt);
			if (Dist > Settings.TeleportDistanceMeters || Ang > Settings.TeleportAngleDegrees ||
			    Speed > Settings.MaxReasonableSpeed || AngSpeed > Settings.MaxReasonableAngularSpeed)
			{
				Buffer.Clear();
				Buffer.Add(Snap);
				CurrentPose = Snap.Pose;
				HasCurrentFlag = true;
				return;
			}
		}
	}

	if (!Buffer.Add(Snap))
	{
		return;
	}
	if (!HasCurrentFlag)
	{
		CurrentPose = Snap.Pose;
		HasCurrentFlag = true;
	}
}

PoseSample PoseChannel::Sample(double RenderServerTime) const
{
	PoseSample Out;
	if (Buffer.Count() == 0)
	{
		Out.State = SampleState::Empty;
		if (HasCurrentFlag)
		{
			Out.Target = CurrentPose;
		}
		return Out;
	}
	if (Buffer.Count() == 1)
	{
		Out.State = SampleState::HoldSingle;
		Out.Target = Buffer.At(0).Pose;
		return Out;
	}

	int FromIdx = 0;
	int ToIdx = 0;
	double T = 0.0;
	if (!Buffer.TryGetBracket(RenderServerTime, FromIdx, ToIdx, T))
	{
		Out.State = SampleState::Empty;
		if (HasCurrentFlag)
		{
			Out.Target = CurrentPose;
		}
		return Out;
	}

	const PoseSnapshot& A = Buffer.At(FromIdx);
	const PoseSnapshot& B = Buffer.At(ToIdx);
	const double Dt = B.Time - A.Time;
	float LinearSpeed = 0.0f;
	float AngularSpeed = 0.0f;
	if (Dt > 1e-6)
	{
		LinearSpeed = SmoothMath::Vec3Distance(A.Pose.Position, B.Pose.Position) / static_cast<float>(Dt);
		AngularSpeed = SmoothMath::QuatAngleDegrees(A.Pose.Rotation, B.Pose.Rotation) / static_cast<float>(Dt);
	}

	if (RenderServerTime <= B.Time + 1e-9)
	{
		Out.State = SampleState::Interpolating;
		Out.Target = PoseSampleData(
		    SmoothMath::Vec3LerpUnclamped(A.Pose.Position, B.Pose.Position, static_cast<float>(T)),
		    SmoothMath::QuatSlerpUnclamped(A.Pose.Rotation, B.Pose.Rotation, static_cast<float>(T)));
		Out.LinearSpeed = LinearSpeed;
		Out.AngularSpeedDeg = AngularSpeed;
		return Out;
	}

	const double Beyond = RenderServerTime - B.Time;
	if (Beyond <= Settings.MaxExtrapolationSeconds && Dt > 1e-6)
	{
		const double TEx = 1.0 + Beyond / Dt;
		Out.State = SampleState::Extrapolating;
		Out.Target = PoseSampleData(
		    SmoothMath::Vec3LerpUnclamped(A.Pose.Position, B.Pose.Position, static_cast<float>(TEx)),
		    SmoothMath::QuatSlerpUnclamped(A.Pose.Rotation, B.Pose.Rotation, static_cast<float>(TEx)));
		Out.LinearSpeed = LinearSpeed;
		Out.AngularSpeedDeg = AngularSpeed;
		return Out;
	}

	Out.State = SampleState::HoldSingle;
	Out.Target = B.Pose;
	Out.LinearSpeed = LinearSpeed;
	Out.AngularSpeedDeg = AngularSpeed;
	return Out;
}

PoseSampleData PoseChannel::Tick(double RenderServerTime, float DeltaTime)
{
	const PoseSample Sampled = Sample(RenderServerTime);

	if (!HasCurrentFlag)
	{
		if (Sampled.State == SampleState::Empty)
		{
			// No data to establish a pose yet (e.g. the channel was Clear()ed while hand tracking
			// was lost). Leave the state untouched so the first snapshot after recovery snaps cleanly.
			return CurrentPose;
		}
		CurrentPose = Sampled.Target;
		HasCurrentFlag = true;
		return CurrentPose;
	}

	if (!Settings.EnableSecondPhaseSmoothing)
	{
		CurrentPose = Sampled.Target;
		return CurrentPose;
	}

	const float Tau = EvaluateAdaptiveTau(Sampled.LinearSpeed, Sampled.AngularSpeedDeg);
	const float Alpha = 1.0f - std::exp(-DeltaTime / (std::max)(1e-5f, Tau));
	CurrentPose.Position = SmoothMath::Vec3Lerp(CurrentPose.Position, Sampled.Target.Position, Alpha);
	CurrentPose.Rotation = SmoothMath::QuatSlerp(CurrentPose.Rotation, Sampled.Target.Rotation, Alpha);
	CurrentPose.Rotation = SmoothMath::QuatNormalize(CurrentPose.Rotation);
	return CurrentPose;
}

float PoseChannel::EvaluateAdaptiveTau(float LinearSpeed, float AngularSpeedDeg) const
{
	const float TSpeed = SmoothMath::Clamp01(LinearSpeed / (std::max)(1e-3f, Settings.SpeedForTauMin()));
	const float TAng = SmoothMath::Clamp01(AngularSpeedDeg / (std::max)(1e-3f, Settings.AngularSpeedForTauMin()));
	const float T = (std::max)(TSpeed, TAng);
	return SmoothMath::Lerp(Settings.TauMaxSeconds, Settings.TauMinSeconds, T);
}

// ---------------------------------------------------------------------------
// RemotePoseInterpolator
// ---------------------------------------------------------------------------

void RemotePoseInterpolator::ClearLastSamples()
{
	LastTickAppliedFlag = false;
	HasHeadSample = false;
	HasRightSample = false;
	HasLeftSample = false;
	HasVirtualSamples.assign(Virtuals.size(), false);
}

void RemotePoseInterpolator::ResetCommon()
{
	HasAnySnapshotFlag = false;
	MovingFloorLocalFlag = false;
	ClearLastSamples();
	LastFlags = 0;
	LastVirtualCount = 0;
	LastRenderDelay = 0.0;
	IntervalEstimator.Reset();
	RelayAge.Reset();
	HasRelaySample = false;
	LastRelaySeq = 0;
	LastRelayPoseTime = 0.0;
	ResetObjectStream();
	OutputData = RemotePoseOutput();
}

void RemotePoseInterpolator::InitializeForAvatar(NetSyncTimeEstimator* Estimator, const NetSyncSmoothingSettings& InSettings,
                                                 float SendRateHz, int VirtualCount)
{
	TimeEstimator = Estimator;
	Settings = InSettings;
	ConfiguredSendIntervalSeconds = 1.0 / (std::max)(1e-6, static_cast<double>(SendRateHz));

	Physical.reset(new PoseChannel(Settings.Physical));
	Head.reset(new PoseChannel(Settings.Head));
	RightHand.reset(new PoseChannel(Settings.Right));
	LeftHand.reset(new PoseChannel(Settings.Left));
	Virtuals.clear();
	for (int Index = 0; Index < VirtualCount; ++Index)
	{
		Virtuals.push_back(std::unique_ptr<PoseChannel>(new PoseChannel(Settings.Virtual)));
	}
	SingleChannel.reset();
	ResetCommon();
}

void RemotePoseInterpolator::InitializeForSingle(NetSyncTimeEstimator* Estimator, const NetSyncSmoothingSettings& InSettings,
                                                 float SendRateHz)
{
	TimeEstimator = Estimator;
	Settings = InSettings;
	ConfiguredSendIntervalSeconds = 1.0 / (std::max)(1e-6, static_cast<double>(SendRateHz));

	SingleChannel.reset(new PoseChannel(Settings.Physical));
	Physical.reset();
	Head.reset();
	RightHand.reset();
	LeftHand.reset();
	Virtuals.clear();
	ResetCommon();
}

void RemotePoseInterpolator::SampleRelayAge(double BroadcastTime, double PoseTime, uint16_t PoseSeq, double LocalNow)
{
	if (BroadcastTime <= 0.0 || PoseTime <= 0.0)
	{
		return;
	}

	bool IsNew = false;
	if (!HasRelaySample)
	{
		IsNew = true;
	}
	else if (PoseSeq != 0 && LastRelaySeq != 0)
	{
		IsNew = SequenceUtil::IsNewer(PoseSeq, LastRelaySeq);
	}
	else
	{
		IsNew = PoseTime > LastRelayPoseTime;
	}
	if (!IsNew)
	{
		return;
	}

	LastRelaySeq = PoseSeq;
	LastRelayPoseTime = PoseTime;
	HasRelaySample = true;
	RelayAge.AddSample(BroadcastTime - PoseTime, LocalNow);
}

void RemotePoseInterpolator::AddSnapshot(const Wire::ClientTransformData& Data, double LocalNow)
{
	if (TimeEstimator == nullptr || !Physical)
	{
		return;
	}

	if ((Data.Flags & Wire::PoseFlags::IsStealth) != 0)
	{
		Clear();
		return;
	}

	const bool MovingFloorLocal = (Data.Flags & Wire::PoseFlags::MovingFloorLocal) != 0;
	if (HasAnySnapshotFlag && MovingFloorLocal != MovingFloorLocalFlag)
	{
		Clear();
	}
	MovingFloorLocalFlag = MovingFloorLocal;
	HasAnySnapshotFlag = true;
	LastFlags = Data.Flags;
	IntervalEstimator.OnPoseTime(Data.PoseTime);
	SampleRelayAge(Data.RelayBroadcastTime, Data.PoseTime, Data.PoseSeq, LocalNow);

	if ((Data.Flags & Wire::PoseFlags::PhysicalValid) != 0)
	{
		Physical->AddSnapshot(Data.PoseTime, Data.PoseSeq, PoseSampleData(Data.Physical.Position, Data.Physical.Rotation));
	}
	else
	{
		Physical->Clear();
	}

	if ((Data.Flags & Wire::PoseFlags::HeadValid) != 0)
	{
		Head->AddSnapshot(Data.PoseTime, Data.PoseSeq, PoseSampleData(Data.Head.Position, Data.Head.Rotation));
	}
	else
	{
		Head->Clear();
	}

	if ((Data.Flags & Wire::PoseFlags::RightValid) != 0)
	{
		RightHand->AddSnapshot(Data.PoseTime, Data.PoseSeq,
		                       PoseSampleData(Data.RightHand.Position, Data.RightHand.Rotation));
	}
	else
	{
		RightHand->Clear();
	}

	if ((Data.Flags & Wire::PoseFlags::LeftValid) != 0)
	{
		LeftHand->AddSnapshot(Data.PoseTime, Data.PoseSeq, PoseSampleData(Data.LeftHand.Position, Data.LeftHand.Rotation));
	}
	else
	{
		LeftHand->Clear();
	}

	if ((Data.Flags & Wire::PoseFlags::VirtualsValid) != 0)
	{
		const size_t Count = (std::min)(Data.Virtuals.size(), Virtuals.size());
		LastVirtualCount = Count;
		for (size_t Index = 0; Index < Count; ++Index)
		{
			const Wire::TransformData& Td = Data.Virtuals[Index];
			Virtuals[Index]->AddSnapshot(Data.PoseTime, Data.PoseSeq, PoseSampleData(Td.Position, Td.Rotation));
		}
	}
	else
	{
		LastVirtualCount = 0;
		for (std::unique_ptr<PoseChannel>& Channel : Virtuals)
		{
			Channel->Clear();
		}
	}
}

void RemotePoseInterpolator::AddSingleSnapshot(double PoseTime, uint16_t PoseSeq, const Wire::Vec3& Position,
                                               const Wire::Quat& Rotation, double BroadcastTime, double LocalNow)
{
	if (!SingleChannel)
	{
		return;
	}
	HasAnySnapshotFlag = true;
	IntervalEstimator.OnPoseTime(PoseTime);
	SampleRelayAge(BroadcastTime, PoseTime, PoseSeq, LocalNow);
	SingleChannel->AddSnapshot(PoseTime, PoseSeq, PoseSampleData(Position, Rotation));
}

void RemotePoseInterpolator::AddObjectSnapshot(int OwnerClientNo, double PoseTime, const Wire::Vec3& Position,
                                               const Wire::Quat& Rotation, double BroadcastTime, double LocalNow)
{
	if (!SingleChannel)
	{
		return;
	}
	if (HasObjectStream && PoseTime <= LastObjectPoseTime)
	{
		return;
	}
	// The first state of a new owner may have been waiting on the server (and the re-broadcast right after the
	// change carries the previous owner's old pose time): do not let it inflate the relay age estimate.
	const bool OwnerChanged = HasObjectStream && (!HasObjectOwner || OwnerClientNo != LastObjectOwner);
	HasObjectStream = true;
	LastObjectPoseTime = PoseTime;
	LastObjectOwner = OwnerClientNo;
	HasObjectOwner = true;

	HasAnySnapshotFlag = true;
	if (OwnerChanged)
	{
		// The gap to the previous owner's last pose is not a send interval: counting it would inflate the interval
		// estimate (and with it the render delay) for seconds.
		IntervalEstimator.BreakChain();
	}
	IntervalEstimator.OnPoseTime(PoseTime);
	SampleRelayAge(OwnerChanged ? 0.0 : BroadcastTime, PoseTime, 0, LocalNow);
	SingleChannel->AddSnapshot(PoseTime, 0, PoseSampleData(Position, Rotation));
}

void RemotePoseInterpolator::ResetObjectStream()
{
	HasObjectStream = false;
	LastObjectPoseTime = 0.0;
	LastObjectOwner = 0;
	HasObjectOwner = false;
}

void RemotePoseInterpolator::Clear()
{
	if (Physical)
	{
		Physical->Clear();
	}
	if (Head)
	{
		Head->Clear();
	}
	if (RightHand)
	{
		RightHand->Clear();
	}
	if (LeftHand)
	{
		LeftHand->Clear();
	}
	if (SingleChannel)
	{
		SingleChannel->Clear();
	}
	for (std::unique_ptr<PoseChannel>& Channel : Virtuals)
	{
		Channel->Clear();
	}
	// The next object state starts a new run: it must not feed the relay age estimate (it may be a re-broadcast).
	HasObjectOwner = false;
	HasAnySnapshotFlag = false;
	MovingFloorLocalFlag = false;
	ClearLastSamples();
	LastFlags = 0;
	LastVirtualCount = 0;
	OutputData.Applied = false;
	OutputData.MovingFloorLocal = false;
}

void RemotePoseInterpolator::FillOutput(RemoteChannelOutput& Out, PoseChannel& Channel, const PoseSampleData& Pose, bool Valid,
                                        const MovingFloorPose* Floor)
{
	Out.Valid = Valid;
	Out.HasPose = Channel.HasCurrent();
	Out.LocalPose = Pose;
	// NetSyncTransformApplier.ApplyBinding: floor.TransformPoint(position), floor.rotation * rotation.
	Out.Pose = Floor != nullptr ? PoseSampleData(MovingFloorTransformPoint(*Floor, Pose.Position),
	                                             Wire::QuaternionMultiply(Floor->Rotation, Pose.Rotation))
	                            : Pose;
}

void RemotePoseInterpolator::ProjectOutput(RemoteChannelOutput& Out, const MovingFloorPose& Floor)
{
	Out.Pose = PoseSampleData(MovingFloorTransformPoint(Floor, Out.LocalPose.Position),
	                          Wire::QuaternionMultiply(Floor.Rotation, Out.LocalPose.Rotation));
}

bool RemotePoseInterpolator::Tick(float DeltaTime, double LocalNow)
{
	return Tick(DeltaTime, LocalNow, nullptr);
}

bool RemotePoseInterpolator::Tick(float DeltaTime, double LocalNow, const MovingFloorPose* MovingFloor)
{
	OutputData.Applied = false;
	OutputData.bFloorHeld = false;
	OutputData.bPhysicalUpdated = false;
	OutputData.bHumanPresenceBound = false;
	LastTickAppliedFlag = false;
	if (TimeEstimator == nullptr || !HasAnySnapshotFlag)
	{
		return false;
	}

	const double ServerNow = TimeEstimator->EstimateServerNow(LocalNow);
	const double SendInterval = IntervalEstimator.EstimatedIntervalSeconds(ConfiguredSendIntervalSeconds);
	const double BufferMul = TimeEstimator->ComputeDynamicBufferMultiplier(
	    SendInterval, Settings.BaseBufferMultiplier, Settings.DynamicBuffer, Settings.DynamicTolerance,
	    Settings.MinBufferMultiplier, Settings.MaxBufferMultiplier);
	// Delay rendering by the buffer (send interval + jitter) plus the measured server relay wait, so
	// snapshots arrive before the render point reaches them.
	const double RenderDelay = BufferMul * SendInterval + RelayAge.Current(LocalNow);
	LastRenderDelay = RenderDelay;
	const double RenderServerTime = ServerNow - RenderDelay;

	OutputData.MovingFloorLocal = MovingFloorLocalFlag;

	if (SingleChannel)
	{
		const PoseSampleData Pose = SingleChannel->Tick(RenderServerTime, DeltaTime);
		FillOutput(OutputData.Single, *SingleChannel, Pose, true, nullptr);
		OutputData.Applied = true;
		LastTickAppliedFlag = true;
		return true;
	}

	// The physical channel is never floor projected and advances even while the floor is unresolved.
	if (Physical)
	{
		const PoseSampleData Pose = Physical->Tick(RenderServerTime, DeltaTime);
		FillOutput(OutputData.Physical, *Physical, Pose, (LastFlags & Wire::PoseFlags::PhysicalValid) != 0, nullptr);
		OutputData.bPhysicalUpdated = true;
	}

	// Floor-local poses without a floor are held: head / hands / virtuals do not advance at all.
	if (MovingFloorLocalFlag && MovingFloor == nullptr)
	{
		OutputData.bFloorHeld = true;
		return false;
	}
	const MovingFloorPose* Floor = MovingFloorLocalFlag ? MovingFloor : nullptr;

	if (Head)
	{
		const PoseSampleData Pose = Head->Tick(RenderServerTime, DeltaTime);
		HasHeadSample = true;
		FillOutput(OutputData.Head, *Head, Pose, (LastFlags & Wire::PoseFlags::HeadValid) != 0, Floor);
	}
	if (RightHand)
	{
		const PoseSampleData Pose = RightHand->Tick(RenderServerTime, DeltaTime);
		HasRightSample = true;
		FillOutput(OutputData.RightHand, *RightHand, Pose, (LastFlags & Wire::PoseFlags::RightValid) != 0, Floor);
	}
	if (LeftHand)
	{
		const PoseSampleData Pose = LeftHand->Tick(RenderServerTime, DeltaTime);
		HasLeftSample = true;
		FillOutput(OutputData.LeftHand, *LeftHand, Pose, (LastFlags & Wire::PoseFlags::LeftValid) != 0, Floor);
	}
	OutputData.Virtuals.resize(Virtuals.size());
	for (size_t Index = 0; Index < Virtuals.size(); ++Index)
	{
		const PoseSampleData Pose = Virtuals[Index]->Tick(RenderServerTime, DeltaTime);
		const bool Valid = (LastFlags & Wire::PoseFlags::VirtualsValid) != 0 && Index < LastVirtualCount;
		if (Index < HasVirtualSamples.size())
		{
			HasVirtualSamples[Index] = true;
		}
		FillOutput(OutputData.Virtuals[Index], *Virtuals[Index], Pose, Valid, Floor);
	}
	OutputData.Applied = true;
	LastTickAppliedFlag = true;

	// NetSyncAvatar.Update: a floor rider's Human Presence follows the smoothed physical pose directly
	// (position as is, yaw only), not the floor-local head.
	if (MovingFloorLocalFlag && Physical && OutputData.Physical.HasPose)
	{
		OutputData.bHumanPresenceBound = true;
		OutputData.HumanPresence = PoseSampleData(OutputData.Physical.Pose.Position,
		                                          Wire::QuaternionFromYawDegrees(ExtractYawDegrees(OutputData.Physical.Pose.Rotation)));
	}
	return true;
}

bool RemotePoseInterpolator::ReapplyLatestMovingFloor(const MovingFloorPose& MovingFloor)
{
	if (!MovingFloorLocalFlag || !LastTickAppliedFlag)
	{
		return false;
	}
	// Keep the network interpolation time fixed, but project the cached floor-local samples through the
	// latest floor pose.
	if (Head && HasHeadSample)
	{
		ProjectOutput(OutputData.Head, MovingFloor);
	}
	if (RightHand && HasRightSample)
	{
		ProjectOutput(OutputData.RightHand, MovingFloor);
	}
	if (LeftHand && HasLeftSample)
	{
		ProjectOutput(OutputData.LeftHand, MovingFloor);
	}
	for (size_t Index = 0; Index < Virtuals.size() && Index < OutputData.Virtuals.size(); ++Index)
	{
		if (Index < HasVirtualSamples.size() && HasVirtualSamples[Index])
		{
			ProjectOutput(OutputData.Virtuals[Index], MovingFloor);
		}
	}
	return true;
}

} // namespace Core
} // namespace StylyNetSync
