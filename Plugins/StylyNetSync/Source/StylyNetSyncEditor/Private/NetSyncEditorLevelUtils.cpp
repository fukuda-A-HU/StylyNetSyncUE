// NetSyncEditorLevelUtils.cpp
// Part of the STYLY-NetSync Unreal Engine port (editor module).
// Ported from STYLY-NetSync Editor/AddNetSyncManager.cs (Apache-2.0), modified. See the header.
#include "NetSyncEditorLevelUtils.h"

#include "Editor.h"
#include "Engine/Level.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "Internationalization/Internationalization.h"
#include "NetSyncManager.h"
#include "ScopedTransaction.h"
#include "StylyNetSyncEditorLog.h"

#define LOCTEXT_NAMESPACE "StylyNetSyncEditorLevel"

namespace StylyNetSyncEditor
{
	UWorld* GetEditorWorld()
	{
		return GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
	}

	ANetSyncManager* FindNetSyncManager(UWorld* World)
	{
		if (World == nullptr)
		{
			return nullptr;
		}
		TActorIterator<ANetSyncManager> It(World);
		return It ? *It : nullptr;
	}

	void AddOrSelectNetSyncManager()
	{
		UWorld* World = GetEditorWorld();
		if (World == nullptr)
		{
			UE_LOG(LogStylyNetSyncEditor, Warning, TEXT("No editor world is open. Open a level first."));
			return;
		}

		if (ANetSyncManager* Existing = FindNetSyncManager(World))
		{
			// One manager per world: only select the existing one.
			GEditor->SelectNone(/*bNoteSelectionChange*/ false, /*bDeselectBSPSurfs*/ true);
			GEditor->SelectActor(Existing, /*bInSelected*/ true, /*bNotify*/ true);
			UE_LOG(LogStylyNetSyncEditor, Log, TEXT("The level already has a NetSync Manager (%s). Selected it."), *Existing->GetActorNameOrLabel());
			return;
		}

		const FScopedTransaction Transaction(LOCTEXT("AddNetSyncManagerTransaction", "Add NetSync Manager"));

		FActorSpawnParameters SpawnParams;
		SpawnParams.OverrideLevel = World->GetCurrentLevel();
		SpawnParams.ObjectFlags = RF_Transactional;
		SpawnParams.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;

		ANetSyncManager* Manager = World->SpawnActor<ANetSyncManager>(ANetSyncManager::StaticClass(), FTransform::Identity, SpawnParams);
		if (Manager == nullptr)
		{
			UE_LOG(LogStylyNetSyncEditor, Error, TEXT("Failed to spawn a NetSync Manager in the current level."));
			return;
		}

		Manager->SetActorLabel(TEXT("NetSyncManager"));

		GEditor->SelectNone(/*bNoteSelectionChange*/ false, /*bDeselectBSPSurfs*/ true);
		GEditor->SelectActor(Manager, /*bInSelected*/ true, /*bNotify*/ true);
		UE_LOG(LogStylyNetSyncEditor, Log, TEXT("Added a NetSync Manager to the current level."));
	}

	bool TryGetServerDiscoveryPortFromLevel(int32& OutPort)
	{
		if (const ANetSyncManager* Manager = FindNetSyncManager(GetEditorWorld()))
		{
			OutPort = Manager->ServerDiscoveryPort;
			return true;
		}
		return false;
	}
} // namespace StylyNetSyncEditor

#undef LOCTEXT_NAMESPACE
