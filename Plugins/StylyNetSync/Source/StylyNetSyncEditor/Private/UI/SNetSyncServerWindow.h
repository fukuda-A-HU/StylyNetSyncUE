// SNetSyncServerWindow.h
// Part of the STYLY-NetSync Unreal Engine port (editor module).
//
// Ported from STYLY-NetSync Editor/StartPythonServerWindow.cs (Apache-2.0), modified: the IMGUI
// EditorWindow becomes a Slate nomad tab; the hand written fields become a details view of
// UNetSyncServerSettings; the command preview is selectable and copyable.
// Original: https://github.com/styly-dev/STYLY-NetSync (commit f9ec825).
#pragma once

#include "CoreMinimal.h"
#include "Input/Reply.h"
#include "Widgets/DeclarativeSyntaxSupport.h"
#include "Widgets/SCompoundWidget.h"

class IDetailsView;
struct FPropertyChangedEvent;

class SNetSyncServerWindow : public SCompoundWidget
{
public:
	SLATE_BEGIN_ARGS(SNetSyncServerWindow) {}
	SLATE_END_ARGS()

	void Construct(const FArguments& InArgs);

	/** Id of the nomad tab. */
	static const FName TabId;

private:
	FText GetCommandText() const;
	FText GetStatusText() const;

	FReply OnStartClicked();
	FReply OnCopyClicked();
	FReply OnResetClicked();
	void OnFinishedChangingProperties(const FPropertyChangedEvent& Event);

	TSharedPtr<IDetailsView> DetailsView;
	FText StatusText;
};
