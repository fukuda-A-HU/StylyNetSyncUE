// StylyNetSyncEditorModule.cpp
// Part of the STYLY-NetSync Unreal Engine port (editor module).
//
// Menu layout (Unity: STYLY/STYLY NetSync/Start NetSync Server and GameObject/STYLY NetSync/NetSyncManager):
//   Tools > STYLY NetSync > Start Python Server...
//                         > Add NetSync Manager to Level
#include "StylyNetSyncEditorModule.h"

#include "Framework/Application/SlateApplication.h"
#include "Framework/Commands/UIAction.h"
#include "Framework/Docking/TabManager.h"
#include "Internationalization/Internationalization.h"
#include "Modules/ModuleManager.h"
#include "NetSyncEditorLevelUtils.h"
#include "ServerLaunch/NetSyncServerLauncher.h"
#include "Textures/SlateIcon.h"
#include "ToolMenus.h"
#include "UI/SNetSyncServerWindow.h"
#include "Widgets/Docking/SDockTab.h"

#define LOCTEXT_NAMESPACE "StylyNetSyncEditor"

namespace
{
	TSharedRef<SDockTab> SpawnServerWindowTab(const FSpawnTabArgs& Args)
	{
		return SNew(SDockTab)
			.TabRole(ETabRole::NomadTab)
			.Label(LOCTEXT("ServerWindowTabLabel", "Start NetSync Server"))
			[
				SNew(SNetSyncServerWindow)
			];
	}

	void OpenServerWindow()
	{
		FGlobalTabmanager::Get()->TryInvokeTab(SNetSyncServerWindow::TabId);
	}

	void FillNetSyncSubMenu(UToolMenu* Menu)
	{
		FToolMenuSection& Section = Menu->AddSection("StylyNetSyncItems");

		Section.AddMenuEntry(
			"StartPythonServer",
			LOCTEXT("StartPythonServerLabel", "Start Python Server..."),
			LOCTEXT("StartPythonServerTooltip", "Open a window that starts the STYLY NetSync Python server (via uvx) in an external terminal."),
			FSlateIcon(),
			FUIAction(FExecuteAction::CreateStatic(&OpenServerWindow)));

		Section.AddMenuEntry(
			"AddNetSyncManager",
			LOCTEXT("AddNetSyncManagerLabel", "Add NetSync Manager to Level"),
			LOCTEXT("AddNetSyncManagerTooltip", "Add a NetSync Manager actor to the current level (selects the existing one if the level already has one)."),
			FSlateIcon(),
			FUIAction(FExecuteAction::CreateStatic(&StylyNetSyncEditor::AddOrSelectNetSyncManager)));
	}
} // namespace

void FStylyNetSyncEditorModule::StartupModule()
{
	StylyNetSyncEditor::SweepStaleTempScripts();

	FGlobalTabmanager::Get()->RegisterNomadTabSpawner(SNetSyncServerWindow::TabId, FOnSpawnTab::CreateStatic(&SpawnServerWindowTab))
		.SetDisplayName(LOCTEXT("ServerWindowTabLabel", "Start NetSync Server"))
		.SetMenuType(ETabSpawnerMenuType::Hidden);

	// Menus can only be extended once UToolMenus is ready.
	UToolMenus::RegisterStartupCallback(FSimpleMulticastDelegate::FDelegate::CreateRaw(this, &FStylyNetSyncEditorModule::RegisterMenus));
}

void FStylyNetSyncEditorModule::ShutdownModule()
{
	UToolMenus::UnRegisterStartupCallback(this);
	UToolMenus::UnregisterOwner(this);

	if (FSlateApplication::IsInitialized())
	{
		FGlobalTabmanager::Get()->UnregisterNomadTabSpawner(SNetSyncServerWindow::TabId);
	}
}

void FStylyNetSyncEditorModule::RegisterMenus()
{
	FToolMenuOwnerScoped OwnerScoped(this);

	UToolMenu* ToolsMenu = UToolMenus::Get()->ExtendMenu("LevelEditor.MainMenu.Tools");
	FToolMenuSection& Section = ToolsMenu->FindOrAddSection("StylyNetSync", LOCTEXT("StylyNetSyncSection", "STYLY NetSync"));
	Section.AddSubMenu(
		"StylyNetSyncSubMenu",
		LOCTEXT("StylyNetSyncSubMenuLabel", "STYLY NetSync"),
		LOCTEXT("StylyNetSyncSubMenuTooltip", "STYLY NetSync tools"),
		FNewToolMenuDelegate::CreateStatic(&FillNetSyncSubMenu));
}

IMPLEMENT_MODULE(FStylyNetSyncEditorModule, StylyNetSyncEditor)

#undef LOCTEXT_NAMESPACE
