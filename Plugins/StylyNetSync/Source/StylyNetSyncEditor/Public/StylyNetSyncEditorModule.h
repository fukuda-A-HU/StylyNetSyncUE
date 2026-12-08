// StylyNetSyncEditorModule.h - editor module interface of the STYLY-NetSync UE port.
#pragma once

#include "CoreMinimal.h"
#include "Modules/ModuleInterface.h"

class FStylyNetSyncEditorModule : public IModuleInterface
{
public:
	virtual void StartupModule() override;
	virtual void ShutdownModule() override;

private:
	void RegisterMenus();
};
