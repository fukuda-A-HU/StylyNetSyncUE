// SNetSyncServerWindow.cpp
// Part of the STYLY-NetSync Unreal Engine port (editor module).
// Ported from STYLY-NetSync Editor/StartPythonServerWindow.cs (Apache-2.0), modified. See the header.
#include "UI/SNetSyncServerWindow.h"

#include "HAL/PlatformApplicationMisc.h"
#include "IDetailsView.h"
#include "Internationalization/Internationalization.h"
#include "Modules/ModuleManager.h"
#include "NetSyncEditorLevelUtils.h"
#include "NetSyncServerSettings.h"
#include "PropertyEditorModule.h"
#include "ServerLaunch/NetSyncServerCommand.h"
#include "ServerLaunch/NetSyncServerLauncher.h"
#include "StylyNetSyncEditorLog.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SMultiLineEditableTextBox.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/SNullWidget.h"
#include "Widgets/Text/STextBlock.h"

#define LOCTEXT_NAMESPACE "StylyNetSyncEditorWindow"

const FName SNetSyncServerWindow::TabId(TEXT("StylyNetSyncServerWindow"));

void SNetSyncServerWindow::Construct(const FArguments& InArgs)
{
	UNetSyncServerSettings* Settings = GetMutableDefault<UNetSyncServerSettings>();

	// Unity: the dialog reflects the discovery port currently configured in the open scene,
	// preferring it over the saved value.
	int32 LevelPort = 0;
	if (StylyNetSyncEditor::TryGetServerDiscoveryPortFromLevel(LevelPort))
	{
		Settings->ServerDiscoveryPort = LevelPort;
	}

	FPropertyEditorModule& PropertyEditorModule = FModuleManager::LoadModuleChecked<FPropertyEditorModule>("PropertyEditor");
	FDetailsViewArgs DetailsArgs;
	DetailsArgs.bAllowSearch = false;
	DetailsArgs.bHideSelectionTip = true;
	DetailsArgs.NameAreaSettings = FDetailsViewArgs::HideNameArea;
	DetailsView = PropertyEditorModule.CreateDetailView(DetailsArgs);
	DetailsView->SetObject(Settings);
	DetailsView->OnFinishedChangingProperties().AddSP(this, &SNetSyncServerWindow::OnFinishedChangingProperties);

	ChildSlot
	[
		SNew(SVerticalBox)

		+ SVerticalBox::Slot()
		.FillHeight(1.0f)
		.Padding(4.0f)
		[
			DetailsView.ToSharedRef()
		]

		+ SVerticalBox::Slot()
		.AutoHeight()
		.Padding(8.0f, 4.0f)
		[
			SNew(STextBlock)
			.Text(LOCTEXT("CommandPreview", "Command Preview (select and copy, or use the button)"))
		]

		+ SVerticalBox::Slot()
		.AutoHeight()
		.Padding(8.0f, 0.0f)
		[
			SNew(SBox)
			.MaxDesiredHeight(110.0f)
			[
				SNew(SMultiLineEditableTextBox)
				.IsReadOnly(true)
				.AutoWrapText(true)
				.Text(this, &SNetSyncServerWindow::GetCommandText)
			]
		]

		+ SVerticalBox::Slot()
		.AutoHeight()
		.Padding(8.0f, 4.0f)
		[
			SNew(STextBlock)
			.AutoWrapText(true)
			.Text(this, &SNetSyncServerWindow::GetStatusText)
		]

		+ SVerticalBox::Slot()
		.AutoHeight()
		.Padding(8.0f)
		[
			SNew(SHorizontalBox)

			+ SHorizontalBox::Slot()
			.AutoWidth()
			[
				SNew(SButton)
				.Text(LOCTEXT("ResetToDefaults", "Reset to Defaults"))
				.OnClicked(this, &SNetSyncServerWindow::OnResetClicked)
			]

			+ SHorizontalBox::Slot()
			.AutoWidth()
			.Padding(4.0f, 0.0f, 0.0f, 0.0f)
			[
				SNew(SButton)
				.Text(LOCTEXT("CopyCommand", "Copy Command"))
				.OnClicked(this, &SNetSyncServerWindow::OnCopyClicked)
			]

			+ SHorizontalBox::Slot()
			.FillWidth(1.0f)
			[
				SNullWidget::NullWidget
			]

			+ SHorizontalBox::Slot()
			.AutoWidth()
			[
				SNew(SButton)
				.Text(LOCTEXT("StartServer", "Start Server"))
				.ToolTipText(LOCTEXT("StartServerTooltip", "Open a terminal and run the STYLY NetSync Python server with the command above."))
				.OnClicked(this, &SNetSyncServerWindow::OnStartClicked)
			]
		]
	];
}

FText SNetSyncServerWindow::GetCommandText() const
{
	const UNetSyncServerSettings* Settings = GetDefault<UNetSyncServerSettings>();
	return FText::FromString(
		Settings->ToLaunchConfig().BuildCommand(Settings->GetSanitizedServerVersion(), StylyNetSyncEditor::EShellQuote::Display));
}

FText SNetSyncServerWindow::GetStatusText() const
{
	return StatusText;
}

FReply SNetSyncServerWindow::OnStartClicked()
{
	UNetSyncServerSettings* Settings = GetMutableDefault<UNetSyncServerSettings>();
	Settings->SaveConfig();

	const StylyNetSyncEditor::FLaunchResult Result =
		StylyNetSyncEditor::LaunchServer(Settings->ToLaunchConfig(), Settings->GetSanitizedServerVersion());
	StatusText = FText::FromString(Result.bStarted
		? FString::Printf(TEXT("%s\nCommand: %s"), *Result.Message, *Result.ExecutedCommand)
		: Result.Message);
	return FReply::Handled();
}

FReply SNetSyncServerWindow::OnCopyClicked()
{
	FPlatformApplicationMisc::ClipboardCopy(*GetCommandText().ToString());
	StatusText = LOCTEXT("CommandCopied", "Command copied to clipboard.");
	UE_LOG(LogStylyNetSyncEditor, Log, TEXT("Command copied to clipboard."));
	return FReply::Handled();
}

FReply SNetSyncServerWindow::OnResetClicked()
{
	UNetSyncServerSettings* Settings = GetMutableDefault<UNetSyncServerSettings>();
	Settings->ResetToDefaults();
	Settings->SaveConfig();
	if (DetailsView.IsValid())
	{
		DetailsView->ForceRefresh();
	}
	return FReply::Handled();
}

void SNetSyncServerWindow::OnFinishedChangingProperties(const FPropertyChangedEvent& Event)
{
	GetMutableDefault<UNetSyncServerSettings>()->SaveConfig();
}

#undef LOCTEXT_NAMESPACE
