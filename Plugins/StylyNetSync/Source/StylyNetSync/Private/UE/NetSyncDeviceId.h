// NetSyncDeviceId.h
// Port of DeviceIdResolver.cs (STYLY-NetSync, Apache-2.0), modified for
// Unreal Engine.
//
// Unity resolves the ID through Device-ID-Provider (a STYLY native plugin that
// needs Android storage permissions), falling back to
// SystemInfo.deviceUniqueIdentifier and finally to a random GUID.
//
// UE port decision: always use a random GUID that is generated once and
// persisted under ProjectSavedDir. Reasons:
//  * FPlatformMisc::GetDeviceId() is deprecated/removed in UE5 and
//    GetLoginId() is MAC/hardware derived, differs per platform, can change
//    (e.g. Android privacy rules) or be empty, and may be a privacy concern.
//  * A persisted GUID is stable across sessions on every platform without any
//    permission dialog, which removes the asynchronous Android permission flow
//    (and the Tick() of the C# version) entirely: resolution is synchronous.
// The ID format matches Guid.NewGuid().ToString() in .NET (lowercase,
// hyphenated), so it looks the same to the server as a Unity client's.
#pragma once

#include "CoreMinimal.h"

class FNetSyncDeviceId
{
public:
	/**
	 * Returns the persisted device ID, creating and saving a new one on first use.
	 * Synchronous and thread-safe; the result is cached for the process lifetime.
	 * If the file cannot be written, a non-persistent ID is still returned.
	 */
	static FString Resolve();

	/** Path of the file that stores the ID (ProjectSavedDir/StylyNetSync/DeviceId.txt). */
	static FString GetStoragePath();

	/** Testing helper: same as Resolve() but with an explicit file and no caching. */
	static FString ResolveFromFile(const FString& FilePath);
};
