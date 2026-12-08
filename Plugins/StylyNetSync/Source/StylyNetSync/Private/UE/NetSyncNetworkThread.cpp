// NetSyncNetworkThread.cpp
#include "NetSyncNetworkThread.h"

#include "HAL/PlatformProcess.h"
#include "HAL/RunnableThread.h"

FNetSyncNetworkThread::FNetSyncNetworkThread(TFunction<void()> InPumpOnce, const TCHAR* InThreadName, float InSleepSeconds)
	: PumpOnce(MoveTemp(InPumpOnce))
	, ThreadName(InThreadName)
	, SleepSeconds(InSleepSeconds)
{
}

FNetSyncNetworkThread::~FNetSyncNetworkThread()
{
	StopAndJoin();
}

bool FNetSyncNetworkThread::Start()
{
	if (Thread != nullptr)
	{
		return false;
	}
	bStopRequested.store(false);
	Thread = FRunnableThread::Create(this, *ThreadName, 0, TPri_Normal);
	return Thread != nullptr;
}

void FNetSyncNetworkThread::Stop()
{
	bStopRequested.store(true);
}

void FNetSyncNetworkThread::StopAndJoin()
{
	Stop();
	if (Thread != nullptr)
	{
		Thread->Kill(true); // calls Stop() again, then waits for Run() to return
		delete Thread;
		Thread = nullptr;
	}
}

bool FNetSyncNetworkThread::Init()
{
	bRunning.store(true);
	return true;
}

uint32 FNetSyncNetworkThread::Run()
{
	while (!bStopRequested.load())
	{
		if (PumpOnce)
		{
			PumpOnce();
		}
		FPlatformProcess::Sleep(SleepSeconds);
	}
	return 0;
}

void FNetSyncNetworkThread::Exit()
{
	bRunning.store(false);
}
