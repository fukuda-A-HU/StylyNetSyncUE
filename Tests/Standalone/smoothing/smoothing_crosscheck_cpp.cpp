// smoothing_crosscheck_cpp.cpp
// Replays a scenario (same format as csref/Program.cs) through the C++ RemotePoseInterpolator in
// single-object mode and prints one line per Tick, for comparison with the C# reference output.

#include "NetSyncSmoothing.h"

#include <cstdio>
#include <cstdlib>
#include <optional>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
#include <string>

using namespace StylyNetSync;
using namespace StylyNetSync::Core;

namespace
{

struct FloorNode
{
	MovingFloorPose Pose;
	bool bDestroyed = false;
};

Wire::TransformData ReadTd(std::istringstream& In)
{
	Wire::TransformData Td;
	In >> Td.Position.X >> Td.Position.Y >> Td.Position.Z >> Td.Rotation.X >> Td.Rotation.Y >> Td.Rotation.Z >> Td.Rotation.W;
	return Td;
}

void ReadFloor(std::istringstream& In, MovingFloorPose& Pose)
{
	In >> Pose.Position.X >> Pose.Position.Y >> Pose.Position.Z >> Pose.Rotation.X >> Pose.Rotation.Y >> Pose.Rotation.Z >> Pose.Rotation.W
	   >> Pose.Scale.X >> Pose.Scale.Y >> Pose.Scale.Z;
}

void PrintSample(std::string& Out, const PoseSampleData& S)
{
	char Buffer[256];
	std::snprintf(Buffer, sizeof(Buffer), " %.9g %.9g %.9g %.9g %.9g %.9g %.9g", static_cast<double>(S.Position.X), static_cast<double>(S.Position.Y),
	              static_cast<double>(S.Position.Z), static_cast<double>(S.Rotation.X), static_cast<double>(S.Rotation.Y),
	              static_cast<double>(S.Rotation.Z), static_cast<double>(S.Rotation.W));
	Out += Buffer;
}

std::string FromHex(const std::string& Token)
{
	if (Token == "-")
	{
		return std::string();
	}
	std::string Out;
	for (size_t K = 0; K + 1 < Token.size(); K += 2)
	{
		Out.push_back(static_cast<char>(std::strtol(Token.substr(K, 2).c_str(), nullptr, 16)));
	}
	return Out;
}

void PrintAvatar(const RemotePoseInterpolator& Interp, bool bApplied, size_t VirtualCount)
{
	const RemotePoseOutput& O = Interp.Output();
	std::string Line = bApplied ? "1" : "0";
	Line += Interp.LastTickApplied() ? " 1" : " 0";
	PrintSample(Line, O.Physical.Pose);
	PrintSample(Line, O.Head.Pose);
	PrintSample(Line, O.RightHand.Pose);
	PrintSample(Line, O.LeftHand.Pose);
	for (size_t K = 0; K < VirtualCount; ++K)
	{
		PrintSample(Line, K < O.Virtuals.size() ? O.Virtuals[K].Pose : PoseSampleData());
	}
	std::printf("%s\n", Line.c_str());
}

void HandleMf(const std::string& Cmd, std::istringstream& In, MovingFloorRegistry& Mf, std::map<std::string, FloorNode>& Nodes)
{
	auto Warn = [](const std::string& Message) { std::printf("W %s\n", Message.c_str()); };
	if (Cmd == "MFRESET")
	{
		Mf = MovingFloorRegistry(Warn);
		Nodes.clear();
	}
	else if (Cmd == "MFREG")
	{
		unsigned long Id = 0;
		std::string Name;
		In >> Id >> Name;
		std::map<std::string, FloorNode>::iterator It = Nodes.find(Name);
		if (It == Nodes.end())
		{
			FloorNode Node;
			ReadFloor(In, Node.Pose);
			It = Nodes.insert(std::make_pair(Name, Node)).first;
		}
		FloorNode* Owner = &It->second;
		const bool bOk = Mf.RegisterFloor(static_cast<uint32_t>(Id), Owner, [Owner](MovingFloorPose& Out) {
			if (Owner->bDestroyed)
			{
				return false;
			}
			Out = Owner->Pose;
			return true;
		});
		std::printf("R %d\n", bOk ? 1 : 0);
	}
	else if (Cmd == "MFMOVE")
	{
		std::string Name;
		In >> Name;
		const std::map<std::string, FloorNode>::iterator Found = Nodes.find(Name);
		if (Found != Nodes.end())
		{
			ReadFloor(In, Found->second.Pose);
		}
	}
	else if (Cmd == "MFKILL")
	{
		std::string Name;
		In >> Name;
		const std::map<std::string, FloorNode>::iterator Found = Nodes.find(Name);
		if (Found != Nodes.end())
		{
			Found->second.bDestroyed = true;
		}
	}
	else if (Cmd == "MFUNREG")
	{
		unsigned long Id = 0;
		In >> Id;
		Mf.UnregisterFloor(static_cast<uint32_t>(Id));
	}
	else if (Cmd == "MFBOARD")
	{
		unsigned long Id = 0;
		In >> Id;
		std::printf("B %d\n", Mf.BoardLocal(static_cast<uint32_t>(Id)) ? 1 : 0);
	}
	else if (Cmd == "MFLEAVE")
	{
		Mf.LeaveLocal();
	}
	else if (Cmd == "MFLOCAL")
	{
		MovingFloorPose Pose;
		const bool bOk = Mf.TryGetLocalFloor(Pose);
		std::string Line = "L " + std::to_string(Mf.LocalFloorId()) + (Mf.HasLocalFloor() ? " 1" : " 0") + (bOk ? " 1" : " 0");
		if (bOk)
		{
			PrintSample(Line, PoseSampleData(Pose.Position, Pose.Rotation));
		}
		std::printf("%s\n", Line.c_str());
	}
	else if (Cmd == "MFSET")
	{
		int ClientNo = 0;
		std::string Token;
		In >> ClientNo >> Token;
		Mf.SetClientFloorId(ClientNo, Token == "~" ? std::optional<std::string>() : std::optional<std::string>(FromHex(Token)));
	}
	else if (Cmd == "MFRM")
	{
		int ClientNo = 0;
		In >> ClientNo;
		Mf.RemoveClient(ClientNo);
	}
	else if (Cmd == "MFCLR")
	{
		int bLocal = 0;
		In >> bLocal;
		Mf.ClearClientStates(bLocal == 1);
	}
	else if (Cmd == "MFGET")
	{
		int ClientNo = 0;
		int bWarn = 0;
		In >> ClientNo >> bWarn;
		MovingFloorPose Pose;
		const bool bOk = Mf.TryGetFloorForClient(ClientNo, bWarn == 1, Pose);
		std::string Line = bOk ? "G 1" : "G 0";
		if (bOk)
		{
			PrintSample(Line, PoseSampleData(Pose.Position, Pose.Rotation));
		}
		std::printf("%s\n", Line.c_str());
	}
	else if (Cmd == "MFFMT")
	{
		unsigned long Id = 0;
		In >> Id;
		std::printf("F %s\n", FormatMovingFloorId(static_cast<uint32_t>(Id)).c_str());
	}
	else if (Cmd == "MFENC")
	{
		unsigned long Id = 0;
		In >> Id;
		std::printf("E [%s]\n", EncodeMovingFloorId(static_cast<uint32_t>(Id)).c_str());
	}
	else if (Cmd == "MFPARSE")
	{
		std::string Token;
		In >> Token;
		uint32_t Id = 0;
		if (TryParseMovingFloorId(FromHex(Token), Id))
		{
			std::printf("P 1 %u\n", static_cast<unsigned>(Id));
		}
		else
		{
			std::printf("P 0\n");
		}
	}
	else if (Cmd == "MFYAW")
	{
		Wire::Quat Q;
		In >> Q.X >> Q.Y >> Q.Z >> Q.W;
		std::printf("Y %.9g\n", static_cast<double>(ExtractYawDegrees(Q)));
	}
}

} // namespace

int main()
{
	NetSyncTimeEstimator Estimator;
	RemotePoseInterpolator Interp;
	NetSyncSmoothingSettings Settings;

	// Avatar (moving floor) harness state.
	NetSyncTimeEstimator AvEst;
	RemotePoseInterpolator AvInterp;
	size_t AvVirtuals = 0;
	MovingFloorPose AvFloor;
	// MovingFloorRegistry harness state.
	std::map<std::string, FloorNode> MfNodes;
	MovingFloorRegistry Mf([](const std::string& Message) { std::printf("W %s\n", Message.c_str()); });

	std::string Line;
	while (std::getline(std::cin, Line))
	{
		std::istringstream In(Line);
		std::string Cmd;
		if (!(In >> Cmd))
		{
			continue;
		}
		if (Cmd == "INIT")
		{
			float Rate = 10.0f;
			In >> Rate;
			Estimator = NetSyncTimeEstimator();
			Interp.InitializeForSingle(&Estimator, Settings, Rate);
		}
		else if (Cmd == "B")
		{
			double Server = 0.0;
			double Local = 0.0;
			In >> Server >> Local;
			Estimator.OnRoomBroadcast(Server, Local);
		}
		else if (Cmd == "S")
		{
			double PoseTime = 0.0;
			unsigned Seq = 0;
			float Px = 0, Py = 0, Pz = 0, Qx = 0, Qy = 0, Qz = 0, Qw = 1;
			double Broadcast = 0.0;
			double LocalNow = 0.0;
			In >> PoseTime >> Seq >> Px >> Py >> Pz >> Qx >> Qy >> Qz >> Qw >> Broadcast >> LocalNow;
			Interp.AddSingleSnapshot(PoseTime, static_cast<uint16_t>(Seq), Wire::Vec3(Px, Py, Pz), Wire::Quat(Qx, Qy, Qz, Qw),
			                         Broadcast, LocalNow);
		}
		else if (Cmd == "T")
		{
			float Dt = 0.0f;
			double LocalNow = 0.0;
			In >> Dt >> LocalNow;
			if (!Interp.Tick(Dt, LocalNow))
			{
				std::printf("NA\n");
				continue;
			}
			const PoseSampleData& Pose = Interp.Output().Single.Pose;
			std::printf("%.9g %.9g %.9g %.9g %.9g %.9g %.9g %.17g\n", static_cast<double>(Pose.Position.X),
			            static_cast<double>(Pose.Position.Y), static_cast<double>(Pose.Position.Z),
			            static_cast<double>(Pose.Rotation.X), static_cast<double>(Pose.Rotation.Y),
			            static_cast<double>(Pose.Rotation.Z), static_cast<double>(Pose.Rotation.W),
			            Interp.LastRenderDelaySeconds());
		}
		else if (Cmd == "AINIT")
		{
			float Rate = 10.0f;
			int Count = 0;
			In >> Rate >> Count;
			AvEst = NetSyncTimeEstimator();
			AvVirtuals = static_cast<size_t>(Count);
			AvInterp.InitializeForAvatar(&AvEst, Settings, Rate, Count);
		}
		else if (Cmd == "AB")
		{
			double Server = 0.0;
			double Local = 0.0;
			In >> Server >> Local;
			AvEst.OnRoomBroadcast(Server, Local);
		}
		else if (Cmd == "AS")
		{
			Wire::ClientTransformData Data;
			unsigned Seq = 0;
			unsigned Flags = 0;
			double LocalNow = 0.0;
			In >> Data.PoseTime >> Seq >> Flags >> Data.RelayBroadcastTime >> LocalNow;
			Data.PoseSeq = static_cast<uint16_t>(Seq);
			Data.Flags = static_cast<uint8_t>(Flags);
			Data.Physical = ReadTd(In);
			Data.Head = ReadTd(In);
			Data.RightHand = ReadTd(In);
			Data.LeftHand = ReadTd(In);
			int Count = 0;
			In >> Count;
			for (int K = 0; K < Count; ++K)
			{
				Data.Virtuals.push_back(ReadTd(In));
			}
			AvInterp.AddSnapshot(Data, LocalNow);
		}
		else if (Cmd == "AT")
		{
			float Dt = 0.0f;
			double LocalNow = 0.0;
			int bFloor = 0;
			In >> Dt >> LocalNow >> bFloor;
			if (!AvInterp.HasAnySnapshot())
			{
				std::printf("NA\n");
				continue;
			}
			if (bFloor != 0)
			{
				ReadFloor(In, AvFloor);
			}
			const bool bApplied = AvInterp.Tick(Dt, LocalNow, bFloor != 0 ? &AvFloor : nullptr);
			PrintAvatar(AvInterp, bApplied, AvVirtuals);
		}
		else if (Cmd == "AR")
		{
			ReadFloor(In, AvFloor);
			const bool bResult = AvInterp.ReapplyLatestMovingFloor(AvFloor);
			std::printf("R %d\n", bResult ? 1 : 0);
			PrintAvatar(AvInterp, AvInterp.LastTickApplied(), AvVirtuals);
		}
		else if (Cmd.compare(0, 2, "MF") == 0)
		{
			HandleMf(Cmd, In, Mf, MfNodes);
		}
	}
	return 0;
}
