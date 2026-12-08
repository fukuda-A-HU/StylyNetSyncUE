// NetSyncStringUtil.h
// Part of the STYLY-NetSync Unreal Engine port (no direct Unity counterpart).
//
// FString <-> std::string (UTF-8) helpers used at the boundary between the UE layer and the
// engine independent Core (which only knows std::string holding UTF-8 bytes).
#pragma once

#include "CoreMinimal.h"

#include <string>
#include <vector>

namespace NetSyncStr
{
	/** FString -> UTF-8 std::string. */
	FORCEINLINE std::string ToStd(const FString& In)
	{
		FTCHARToUTF8 Conv(*In);
		// Get() is ANSICHAR* or UTF8CHAR* depending on the engine version / platform: go through char.
		return std::string(reinterpret_cast<const char*>(Conv.Get()), static_cast<size_t>(Conv.Length()));
	}

	/** UTF-8 std::string -> FString. */
	FORCEINLINE FString FromStd(const std::string& In)
	{
		FUTF8ToTCHAR Conv(In.c_str(), static_cast<int32>(In.size()));
		return FString::ConstructFromPtrSize(Conv.Get(), Conv.Length());
	}

	FORCEINLINE std::vector<std::string> ToStdVector(const TArray<FString>& In)
	{
		std::vector<std::string> Out;
		Out.reserve(static_cast<size_t>(In.Num()));
		for (const FString& Item : In)
		{
			Out.push_back(ToStd(Item));
		}
		return Out;
	}

	FORCEINLINE TArray<FString> FromStdVector(const std::vector<std::string>& In)
	{
		TArray<FString> Out;
		Out.Reserve(static_cast<int32>(In.size()));
		for (const std::string& Item : In)
		{
			Out.Add(FromStd(Item));
		}
		return Out;
	}
}
