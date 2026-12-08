// NetSyncDeviceId.cpp
// See NetSyncDeviceId.h (port of DeviceIdResolver.cs).
#include "NetSyncDeviceId.h"

#include "HAL/CriticalSection.h"
#include "HAL/FileManager.h"
#include "Misc/FileHelper.h"
#include "Misc/Guid.h"
#include "Misc/Paths.h"
#include "Misc/ScopeLock.h"

#include "StylyNetSyncLog.h"

namespace
{
	FCriticalSection NetSyncDeviceId_Lock;
	FString NetSyncDeviceId_Cached;

	// Accepts any non-empty, reasonably short, single-line ID so a manually
	// edited file keeps working.
	bool NetSyncDeviceId_IsAcceptable(const FString& Id)
	{
		return !Id.IsEmpty() && Id.Len() <= 128 && !Id.Contains(TEXT("\n")) && !Id.Contains(TEXT("\r"));
	}
}

FString FNetSyncDeviceId::GetStoragePath()
{
	return FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("StylyNetSync"), TEXT("DeviceId.txt"));
}

FString FNetSyncDeviceId::ResolveFromFile(const FString& FilePath)
{
	FString Existing;
	if (FFileHelper::LoadFileToString(Existing, *FilePath))
	{
		Existing.TrimStartAndEndInline();
		if (NetSyncDeviceId_IsAcceptable(Existing))
		{
			return Existing;
		}
	}

	// Same textual format as .NET Guid.NewGuid().ToString().
	const FString NewId = FGuid::NewGuid().ToString(EGuidFormats::DigitsWithHyphensLower);

	IFileManager::Get().MakeDirectory(*FPaths::GetPath(FilePath), true);
	if (!FFileHelper::SaveStringToFile(NewId, *FilePath))
	{
		UE_LOG(LogStylyNetSync, Warning, TEXT("Could not persist device ID to '%s'; using a non-persistent ID"), *FilePath);
	}
	return NewId;
}

FString FNetSyncDeviceId::Resolve()
{
	FScopeLock Lock(&NetSyncDeviceId_Lock);
	if (NetSyncDeviceId_Cached.IsEmpty())
	{
		NetSyncDeviceId_Cached = ResolveFromFile(GetStoragePath());
	}
	return NetSyncDeviceId_Cached;
}
