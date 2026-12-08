// StylyNetSyncModule.cpp
#include "StylyNetSyncModule.h"
#include "StylyNetSyncLog.h"
#include "Modules/ModuleManager.h"

DEFINE_LOG_CATEGORY(LogStylyNetSync);

void FStylyNetSyncModule::StartupModule()
{
	UE_LOG(LogStylyNetSync, Log, TEXT("StylyNetSync module started"));
}

void FStylyNetSyncModule::ShutdownModule()
{
	UE_LOG(LogStylyNetSync, Log, TEXT("StylyNetSync module shut down"));
}

IMPLEMENT_MODULE(FStylyNetSyncModule, StylyNetSync)
