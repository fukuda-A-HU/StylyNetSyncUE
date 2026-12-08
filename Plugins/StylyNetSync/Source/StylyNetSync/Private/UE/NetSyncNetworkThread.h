// NetSyncNetworkThread.h
// Part of the STYLY-NetSync Unreal Engine port. Counterpart of the dedicated
// network threads used by the Unity client (ConnectionManager / NetMQ poller).
//
// A tiny generic worker: it repeatedly runs one "pump" callback (poll sockets,
// flush send queues, parse incoming frames, ...) and sleeps for a short period
// in between. It knows nothing about ZMTP or NetSync.
#pragma once

#include "CoreMinimal.h"
#include "HAL/Runnable.h"

#include <atomic>

class FRunnableThread;

class FNetSyncNetworkThread final : public FRunnable
{
public:
	/**
	 * @param InPumpOnce      One iteration of work. Runs on the worker thread.
	 *                        Must not call Stop()/StopAndJoin() on this object.
	 * @param InThreadName    Name shown in debuggers/profilers.
	 * @param InSleepSeconds  Sleep between iterations (default 1 ms). 0 yields
	 *                        the time slice only.
	 */
	explicit FNetSyncNetworkThread(TFunction<void()> InPumpOnce, const TCHAR* InThreadName = TEXT("StylyNetSyncNetwork"), float InSleepSeconds = 0.001f);

	/** Stops and joins the thread (safe to call even if never started). */
	virtual ~FNetSyncNetworkThread() override;

	FNetSyncNetworkThread(const FNetSyncNetworkThread&) = delete;
	FNetSyncNetworkThread& operator=(const FNetSyncNetworkThread&) = delete;

	/**
	 * Creates and starts the worker thread. Returns false if the thread could not
	 * be created (e.g. a platform without multithreading) or was already started.
	 */
	bool Start();

	/** Requests the loop to end (non-blocking). Also what FRunnableThread::Kill calls. */
	virtual void Stop() override;

	/** Requests stop and blocks until the worker thread has exited. Idempotent. */
	void StopAndJoin();

	/** True between a successful Start() and the end of the loop. */
	bool IsRunning() const { return bRunning.load(); }

	// FRunnable
	virtual bool Init() override;
	virtual uint32 Run() override;
	virtual void Exit() override;

private:
	TFunction<void()> PumpOnce;
	FString ThreadName;
	float SleepSeconds;

	FRunnableThread* Thread = nullptr;
	std::atomic<bool> bStopRequested{false};
	std::atomic<bool> bRunning{false};
};
