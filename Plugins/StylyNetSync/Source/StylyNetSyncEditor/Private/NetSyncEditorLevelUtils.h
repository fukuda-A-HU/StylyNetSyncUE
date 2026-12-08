// NetSyncEditorLevelUtils.h
// Part of the STYLY-NetSync Unreal Engine port (editor module).
//
// Level helpers for the editor menus. Ported from STYLY-NetSync Editor/AddNetSyncManager.cs and
// StartPythonServer.TryGetServerDiscoveryPortFromScene (Apache-2.0), modified: scene -> editor world,
// prefab instantiation -> spawning ANetSyncManager.
#pragma once

#include "CoreMinimal.h"

class ANetSyncManager;
class UWorld;

namespace StylyNetSyncEditor
{
	/** The world currently edited in the level editor (never a PIE world), or nullptr. */
	UWorld* GetEditorWorld();

	/** First ANetSyncManager in World (any level), or nullptr. */
	ANetSyncManager* FindNetSyncManager(UWorld* World);

	/**
	 * Menu command "Add NetSync Manager to Level": select the existing manager, or spawn one inside an undoable
	 * transaction and select it.
	 */
	void AddOrSelectNetSyncManager();

	/** ServerDiscoveryPort of the manager in the editor world. Returns false if the level has no manager. */
	bool TryGetServerDiscoveryPortFromLevel(int32& OutPort);
} // namespace StylyNetSyncEditor
