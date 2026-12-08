// NetSyncServerLauncher.cpp
// Part of the STYLY-NetSync Unreal Engine port (editor module).
// Ported from STYLY-NetSync Editor/StartPythonServer.cs (Apache-2.0), modified. See the header.
#include "ServerLaunch/NetSyncServerLauncher.h"

#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "Internationalization/Internationalization.h"
#include "Internationalization/Text.h"
#include "Misc/DateTime.h"
#include "Misc/FileHelper.h"
#include "Misc/Guid.h"
#include "Misc/MessageDialog.h"
#include "Misc/Paths.h"
#include "StylyNetSyncEditorLog.h"

#define LOCTEXT_NAMESPACE "StylyNetSyncEditorLauncher"

namespace StylyNetSyncEditor
{
	namespace
	{
		const TCHAR* const TempScriptPrefix = TEXT("start_styly_netsync_server_");
		constexpr double TempScriptMaxAgeHours = 24.0;

		// ------------------------------------------------------------------------------------------
		// Script templates. Placeholders: {{CMD}} = uvx command quoted for the shell,
		// {{CMD_ESC}} = the same command escaped for use inside a single quoted string of the shell.
		// ------------------------------------------------------------------------------------------

		const ANSICHAR* const WindowsScriptTemplate = R"NS(
Clear-Host
Write-Host 'STYLY NetSync Python Server' -ForegroundColor Cyan
Write-Host '============================' -ForegroundColor Cyan
Write-Host ''

# Check if uv exists
$uvExists = Get-Command uv -ErrorAction SilentlyContinue
if (-not $uvExists) {
    Write-Host 'uv is not installed on your system.' -ForegroundColor Yellow
    Write-Host ''

    # Check if winget exists
    $wingetExists = Get-Command winget -ErrorAction SilentlyContinue
    if ($wingetExists) {
        Write-Host 'Would you like to install uv using winget?'
        Write-Host 'This will run: winget install --id=astral-sh.uv -e'
        Write-Host ''
        $response = Read-Host 'Install uv? (y/n)'
        if ($response -eq 'y' -or $response -eq 'Y') {
            Write-Host 'Installing uv with winget...' -ForegroundColor Green
            winget install --id=astral-sh.uv -e
            if ($LASTEXITCODE -eq 0) {
                Write-Host 'uv installed successfully!' -ForegroundColor Green
                # Refresh PATH
                $env:Path = [System.Environment]::GetEnvironmentVariable('Path','Machine') + ';' + [System.Environment]::GetEnvironmentVariable('Path','User')
            } else {
                Write-Host 'Failed to install uv. Please install it manually.' -ForegroundColor Red
                Write-Host 'Visit: https://docs.astral.sh/uv/getting-started/installation/'
                Read-Host 'Press Enter to exit'
                exit 1
            }
        } else {
            Write-Host 'Installation cancelled.' -ForegroundColor Yellow
            Read-Host 'Press Enter to exit'
            exit 1
        }
    } else {
        Write-Host 'winget is not available. Please install uv manually.' -ForegroundColor Red
        Write-Host 'You can install it from: https://docs.astral.sh/uv/getting-started/installation/'
        Write-Host ''
        Write-Host 'Or use PowerShell (Run as Administrator):' -ForegroundColor Yellow
        Write-Host 'powershell -ExecutionPolicy ByPass -c "irm https://astral.sh/uv/install.ps1 | iex"' -ForegroundColor Gray
        Read-Host 'Press Enter to exit'
        exit 1
    }
}

# Check uv version (--exclude-newer-package requires uv >= 0.9.2)
$uvVersionStr = (uv --version 2>$null) -replace 'uv ', ''
$uvParts = $uvVersionStr -split '\.'
$uvMajor = [int]$uvParts[0]
$uvMinor = [int]$uvParts[1]
$uvPatch = [int]($uvParts[2] -replace '[^0-9].*','')

$uvTooOld = $false
if ($uvMajor -lt 0) { $uvTooOld = $true }
elseif ($uvMajor -eq 0) {
    if ($uvMinor -lt 9) { $uvTooOld = $true }
    elseif ($uvMinor -eq 9 -and $uvPatch -lt 2) { $uvTooOld = $true }
}

if ($uvTooOld) {
    Write-Host "Your uv version ($uvVersionStr) is too old. Version 0.9.2 or later is required." -ForegroundColor Red
    Write-Host ''
    Write-Host 'Please update uv by running:' -ForegroundColor Yellow
    Write-Host '  uv self update' -ForegroundColor White
    Write-Host ''
    Read-Host 'Press Enter to exit'
    exit 1
}

Write-Host ''
Write-Host 'Running: {{CMD_ESC}}' -ForegroundColor Cyan
Write-Host ''
Write-Host '=========================================' -ForegroundColor Cyan
Write-Host ''

# Resolve the package. Try online first (downloads if needed); only if that fails
# (e.g. no network) retry from uv's offline cache. The '--version' probe exits
# immediately without starting the server, so this never restarts a running server.
Invoke-Expression '{{CMD_ESC}} --version' *> $null
if ($LASTEXITCODE -ne 0) {
    # Preserve any pre-existing UV_OFFLINE so we can restore it if the offline probe fails.
    $hadOffline = Test-Path Env:\UV_OFFLINE
    $prevOffline = if ($hadOffline) { $env:UV_OFFLINE } else { $null }
    $env:UV_OFFLINE = '1'
    Invoke-Expression '{{CMD_ESC}} --version' *> $null
    if ($LASTEXITCODE -eq 0) {
        Write-Host 'Online resolution failed. Using cached packages (offline mode).' -ForegroundColor Yellow
        Write-Host ''
    } elseif ($hadOffline) {
        $env:UV_OFFLINE = $prevOffline
    } else {
        Remove-Item Env:\UV_OFFLINE -ErrorAction SilentlyContinue
    }
}

# Start the server
{{CMD}}

# Keep terminal open if server exits
Write-Host ''
Write-Host 'Server stopped.' -ForegroundColor Yellow
Read-Host 'Press Enter to exit'
)NS";

		const ANSICHAR* const PosixHeader = R"NS(#!/bin/bash
clear
echo 'STYLY NetSync Python Server'
echo '============================'
echo ''

# Check if uv exists
if ! command -v uv &> /dev/null; then
    echo 'uv is not installed on your system.'
    echo ''
)NS";

		// macOS: offer Homebrew first, then the official installer.
		const ANSICHAR* const PosixUvInstallMac = R"NS(
    # Check if brew exists
    if command -v brew &> /dev/null; then
        echo 'Homebrew is installed. Would you like to install uv using brew?'
        echo 'This will run: brew install uv'
        echo ''
        read -p 'Install uv? (y/n): ' -n 1 -r
        echo ''
        if [[ $REPLY =~ ^[Yy]$ ]]; then
            echo 'Installing uv with Homebrew...'
            brew install uv
            if [ $? -eq 0 ]; then
                echo 'uv installed successfully!'
            else
                echo 'Failed to install uv. Please install it manually.'
                read -p 'Press any key to exit...'
                exit 1
            fi
        else
            echo 'Installation cancelled.'
            read -p 'Press any key to exit...'
            exit 1
        fi
    else
        echo 'Homebrew is not installed. Would you like to install uv using the official installer?'
        echo 'This will run: curl -LsSf https://astral.sh/uv/install.sh | sh'
        echo ''
        read -p 'Install uv? (y/n): ' -n 1 -r
        echo ''
        if [[ $REPLY =~ ^[Yy]$ ]]; then
            echo 'Installing uv with the official installer...'
            curl -LsSf https://astral.sh/uv/install.sh | sh
            if [ $? -eq 0 ]; then
                echo 'uv installed successfully!'
                # Add uv to PATH for current session
                export PATH="$HOME/.local/bin:$PATH"
            else
                echo 'Failed to install uv. Please install it manually.'
                read -p 'Press any key to exit...'
                exit 1
            fi
        else
            echo 'Installation cancelled.'
            read -p 'Press any key to exit...'
            exit 1
        fi
    fi
)NS";

		// Linux: official installer only.
		const ANSICHAR* const PosixUvInstallLinux = R"NS(
    echo 'Would you like to install uv using the official installer?'
    echo 'This will run: curl -LsSf https://astral.sh/uv/install.sh | sh'
    echo ''
    read -p 'Install uv? (y/n): ' -n 1 -r
    echo ''
    if [[ $REPLY =~ ^[Yy]$ ]]; then
        echo 'Installing uv with the official installer...'
        curl -LsSf https://astral.sh/uv/install.sh | sh
        if [ $? -eq 0 ]; then
            echo 'uv installed successfully!'
            # Add uv to PATH for current session
            export PATH="$HOME/.local/bin:$PATH"
        else
            echo 'Failed to install uv. Please install it manually.'
            read -p 'Press any key to exit...'
            exit 1
        fi
    else
        echo 'Installation cancelled.'
        read -p 'Press any key to exit...'
        exit 1
    fi
)NS";

		const ANSICHAR* const PosixFooter = R"NS(fi

# Check uv version (--exclude-newer-package requires uv >= 0.9.2)
UV_VERSION=$(uv --version 2>/dev/null | sed 's/uv //')
UV_MAJOR=$(echo "$UV_VERSION" | cut -d. -f1)
UV_MINOR=$(echo "$UV_VERSION" | cut -d. -f2)
UV_PATCH=$(echo "$UV_VERSION" | cut -d. -f3 | sed 's/[^0-9].*//')
UV_MIN_MAJOR=0
UV_MIN_MINOR=9
UV_MIN_PATCH=2

UV_TOO_OLD=0
if [ "$UV_MAJOR" -lt "$UV_MIN_MAJOR" ] 2>/dev/null; then
    UV_TOO_OLD=1
elif [ "$UV_MAJOR" -eq "$UV_MIN_MAJOR" ] 2>/dev/null; then
    if [ "$UV_MINOR" -lt "$UV_MIN_MINOR" ] 2>/dev/null; then
        UV_TOO_OLD=1
    elif [ "$UV_MINOR" -eq "$UV_MIN_MINOR" ] 2>/dev/null; then
        if [ "$UV_PATCH" -lt "$UV_MIN_PATCH" ] 2>/dev/null; then
            UV_TOO_OLD=1
        fi
    fi
fi

if [ "$UV_TOO_OLD" -eq 1 ]; then
    echo "Your uv version ($UV_VERSION) is too old. Version 0.9.2 or later is required."
    echo ''
    echo 'Please update uv by running:'
    echo '  uv self update'
    echo ''
    read -p 'Press any key to exit...'
    exit 1
fi

echo ''
echo 'Running: {{CMD_ESC}}'
echo ''
echo '========================================='
echo ''

# Resolve the package. Try online first (downloads if needed); only if that fails
# (e.g. no network) retry from uv's offline cache. The '--version' probe exits
# immediately without starting the server, so this never restarts a running server.
if ! {{CMD}} --version >/dev/null 2>&1; then
    if UV_OFFLINE=1 {{CMD}} --version >/dev/null 2>&1; then
        echo 'Online resolution failed. Using cached packages (offline mode).'
        echo ''
        export UV_OFFLINE=1
    fi
fi

# Start the server
{{CMD}}

# Keep terminal open if server exits
echo ''
echo 'Server stopped.'
read -p 'Press any key to exit...'
)NS";

		FString ApplyCommand(const FString& Template, const FString& UvxCommand, const FString& EscapedCommand)
		{
			FString Script = Template;
			// {{CMD_ESC}} first: it does not contain {{CMD}} as a substring, but keep the order explicit.
			Script = Script.Replace(TEXT("{{CMD_ESC}}"), *EscapedCommand, ESearchCase::CaseSensitive);
			Script = Script.Replace(TEXT("{{CMD}}"), *UvxCommand, ESearchCase::CaseSensitive);
			return Script;
		}

		FString MakeTempScriptPath(const TCHAR* Extension)
		{
			return FPaths::Combine(
				FPlatformProcess::UserTempDir(),
				FString::Printf(TEXT("%s%s.%s"), TempScriptPrefix, *FGuid::NewGuid().ToString(EGuidFormats::Digits), Extension));
		}

#if PLATFORM_WINDOWS || PLATFORM_LINUX
		FString GetProjectRoot()
		{
			return FPaths::ConvertRelativePathToFull(FPaths::ProjectDir());
		}
#endif

#if PLATFORM_WINDOWS
		FLaunchResult LaunchWindows(const FNetSyncServerLaunchConfig& Config, const FString& ServerVersion)
		{
			FLaunchResult Result;
			const FString UvxCommand = Config.BuildCommand(ServerVersion, EShellQuote::PowerShell);
			Result.ExecutedCommand = UvxCommand;

			// Same notice as the Unity version: the script runs with ExecutionPolicy Bypass for this session only.
			const auto Answer = FMessageDialog::Open(
				EAppMsgType::YesNo,
				LOCTEXT("ExecPolicyMessage",
					"The server startup script will run with PowerShell's ExecutionPolicy set to Bypass for this session only. "
					"This is required to run the installation script but does not affect your system's security settings permanently.\n\n"
					"Do you want to proceed?"),
				LOCTEXT("ExecPolicyTitle", "PowerShell Execution Policy"));
			if (Answer != EAppReturnType::Yes)
			{
				Result.Message = TEXT("Server startup cancelled by user.");
				return Result;
			}

			const FString ScriptPath = MakeTempScriptPath(TEXT("ps1"));
			const FString Script = ApplyCommand(FString(WindowsScriptTemplate), UvxCommand, EscapeForPowerShellSingleQuote(UvxCommand));
			// UTF-8 with BOM so that Windows PowerShell 5.1 reads non ASCII paths correctly.
			if (!FFileHelper::SaveStringToFile(Script, *ScriptPath, FFileHelper::EEncodingOptions::ForceUTF8))
			{
				Result.Message = FString::Printf(TEXT("Failed to write the launch script: %s"), *ScriptPath);
				return Result;
			}

			// "cmd /c start" guarantees a new visible console window even when the editor itself has no console.
			const FString Params = FString::Printf(
				TEXT("/c start \"STYLY NetSync Server\" powershell.exe -NoExit -ExecutionPolicy Bypass -File \"%s\""), *ScriptPath);
			const FString WorkDir = GetProjectRoot();
			FProcHandle Handle = FPlatformProcess::CreateProc(
				TEXT("cmd.exe"), *Params, /*bLaunchDetached*/ false, /*bLaunchHidden*/ true, /*bLaunchReallyHidden*/ false,
				nullptr, 0, *WorkDir, nullptr);
			if (!Handle.IsValid())
			{
				Result.Message = TEXT("Failed to start PowerShell (cmd.exe /c start powershell.exe).");
				return Result;
			}
			FPlatformProcess::CloseProc(Handle);

			Result.bStarted = true;
			Result.Message = FString::Printf(TEXT("Starting Python server in PowerShell... (script: %s)"), *ScriptPath);
			return Result;
		}
#endif // PLATFORM_WINDOWS

#if PLATFORM_MAC || PLATFORM_LINUX
		/** Write the bash script to a temp file. Returns the path, or an empty string on failure. */
		FString WritePosixScript(const FString& Script)
		{
			const FString ScriptPath = MakeTempScriptPath(TEXT("sh"));
			// No BOM (it would break the shebang) and LF line endings only.
			const FString Normalized = Script.Replace(TEXT("\r"), TEXT(""));
			if (!FFileHelper::SaveStringToFile(Normalized, *ScriptPath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
			{
				return FString();
			}
			return ScriptPath;
		}
#endif

#if PLATFORM_MAC
		FString EscapeForAppleScript(const FString& Text)
		{
			return Text
				.Replace(TEXT("\\"), TEXT("\\\\"))
				.Replace(TEXT("\""), TEXT("\\\""))
				.Replace(TEXT("\r"), TEXT("\\r"))
				.Replace(TEXT("\n"), TEXT("\\n"));
		}

		FLaunchResult LaunchMac(const FNetSyncServerLaunchConfig& Config, const FString& ServerVersion)
		{
			FLaunchResult Result;
			const FString UvxCommand = Config.BuildCommand(ServerVersion, EShellQuote::Posix);
			Result.ExecutedCommand = UvxCommand;

			const FString ScriptPath = WritePosixScript(BuildPosixScript(UvxCommand, /*bMac*/ true));
			if (ScriptPath.IsEmpty())
			{
				Result.Message = TEXT("Failed to write the launch script.");
				return Result;
			}

			// An AppleScript file started as "osascript <file>": a single, double quoted argument. (Passing the script with -e
			// needs escaped quotes inside the argument, which UE's Mac CreateProc does not interpret.) The script runs the
			// shell script through "bash <script>" so that no executable bit is needed.
			const FString Escaped = EscapeForAppleScript(TEXT("/bin/bash ") + QuoteValue(ScriptPath, EShellQuote::Posix));
			const FString AppleScript = FString::Printf(
				TEXT("tell application \"Terminal\"\n\tdo script \"%s\"\n\tactivate\nend tell\n"), *Escaped);
			const FString AppleScriptPath = MakeTempScriptPath(TEXT("applescript"));
			if (!FFileHelper::SaveStringToFile(AppleScript, *AppleScriptPath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
			{
				Result.Message = FString::Printf(TEXT("Failed to write the AppleScript file: %s"), *AppleScriptPath);
				return Result;
			}
			const FString Params = FString::Printf(TEXT("\"%s\""), *AppleScriptPath);

			FProcHandle Handle = FPlatformProcess::CreateProc(
				TEXT("osascript"), *Params, /*bLaunchDetached*/ true, /*bLaunchHidden*/ true, /*bLaunchReallyHidden*/ true,
				nullptr, 0, nullptr, nullptr);
			if (!Handle.IsValid())
			{
				Result.Message = TEXT("Failed to start Terminal with osascript. Make sure 'osascript' and the Terminal application are available.");
				return Result;
			}
			FPlatformProcess::CloseProc(Handle);

			Result.bStarted = true;
			Result.Message = FString::Printf(TEXT("Starting Python server in Terminal... (script: %s)"), *ScriptPath);
			return Result;
		}
#endif // PLATFORM_MAC

#if PLATFORM_LINUX
		FLaunchResult LaunchLinux(const FNetSyncServerLaunchConfig& Config, const FString& ServerVersion)
		{
			FLaunchResult Result;
			const FString UvxCommand = Config.BuildCommand(ServerVersion, EShellQuote::Posix);
			Result.ExecutedCommand = UvxCommand;

			// Same order as the Unity version.
			static const TCHAR* const Terminals[] = {TEXT("gnome-terminal"), TEXT("konsole"), TEXT("xterm"), TEXT("x-terminal-emulator")};
			FString AvailableTerminal;
			for (const TCHAR* Terminal : Terminals)
			{
				int32 ReturnCode = -1;
				FString StdOut;
				FString StdErr;
				if (FPlatformProcess::ExecProcess(TEXT("/usr/bin/which"), Terminal, &ReturnCode, &StdOut, &StdErr) && ReturnCode == 0)
				{
					AvailableTerminal = Terminal;
					break;
				}
			}
			if (AvailableTerminal.IsEmpty())
			{
				Result.Message = TEXT("No supported terminal emulator found. Please install gnome-terminal, konsole, or xterm.");
				return Result;
			}

			const FString ScriptPath = WritePosixScript(BuildPosixScript(UvxCommand, /*bMac*/ false));
			if (ScriptPath.IsEmpty())
			{
				Result.Message = TEXT("Failed to write the launch script.");
				return Result;
			}

			// UE's Unix CreateProc splits the parameter string on spaces and understands double quotes only (a single quoted
			// path would reach bash with the quote characters). The script path is a GUID under the temp directory.
			const FString Params = (AvailableTerminal == TEXT("gnome-terminal"))
				? FString::Printf(TEXT("-- bash \"%s\""), *ScriptPath)
				: FString::Printf(TEXT("-e bash \"%s\""), *ScriptPath);
			const FString WorkDir = GetProjectRoot();

			FProcHandle Handle = FPlatformProcess::CreateProc(
				*AvailableTerminal, *Params, /*bLaunchDetached*/ true, /*bLaunchHidden*/ false, /*bLaunchReallyHidden*/ false,
				nullptr, 0, *WorkDir, nullptr);
			if (!Handle.IsValid())
			{
				Result.Message = FString::Printf(TEXT("Failed to start %s."), *AvailableTerminal);
				return Result;
			}
			FPlatformProcess::CloseProc(Handle);

			Result.bStarted = true;
			Result.Message = FString::Printf(TEXT("Starting Python server in %s... (script: %s)"), *AvailableTerminal, *ScriptPath);
			return Result;
		}
#endif // PLATFORM_LINUX
	} // namespace

	FString BuildWindowsScript(const FString& UvxCommand)
	{
		return ApplyCommand(FString(WindowsScriptTemplate), UvxCommand, EscapeForPowerShellSingleQuote(UvxCommand));
	}

	FString BuildPosixScript(const FString& UvxCommand, bool bMac)
	{
		const FString Template = FString(PosixHeader) + FString(bMac ? PosixUvInstallMac : PosixUvInstallLinux) + FString(PosixFooter);
		return ApplyCommand(Template, UvxCommand, EscapeForBashSingleQuote(UvxCommand));
	}

	FLaunchResult LaunchServer(const FNetSyncServerLaunchConfig& Config, const FString& ServerVersion)
	{
		FLaunchResult Result;
#if PLATFORM_WINDOWS
		Result = LaunchWindows(Config, ServerVersion);
#elif PLATFORM_MAC
		Result = LaunchMac(Config, ServerVersion);
#elif PLATFORM_LINUX
		Result = LaunchLinux(Config, ServerVersion);
#else
		Result.Message = TEXT("Starting the Python server is only supported on Windows, macOS, and Linux.");
#endif
		if (Result.bStarted)
		{
			UE_LOG(LogStylyNetSyncEditor, Log, TEXT("%s"), *Result.Message);
		}
		else
		{
			UE_LOG(LogStylyNetSyncEditor, Warning, TEXT("%s"), *Result.Message);
		}
		return Result;
	}

	void SweepStaleTempScripts()
	{
		const FString TempDir = FPlatformProcess::UserTempDir();
		if (TempDir.IsEmpty())
		{
			return;
		}

		const FDateTime Cutoff = FDateTime::UtcNow() - FTimespan::FromHours(TempScriptMaxAgeHours);
		for (const TCHAR* Extension : {TEXT("ps1"), TEXT("sh"), TEXT("applescript")})
		{
			TArray<FString> Files;
			IFileManager::Get().FindFiles(Files, *FPaths::Combine(TempDir, FString::Printf(TEXT("%s*.%s"), TempScriptPrefix, Extension)), true, false);
			for (const FString& File : Files)
			{
				const FString FullPath = FPaths::Combine(TempDir, File);
				if (IFileManager::Get().GetTimeStamp(*FullPath) < Cutoff)
				{
					// Ignore individual failures (file in use, permissions, ...).
					IFileManager::Get().Delete(*FullPath, /*RequireExists*/ false, /*EvenReadOnly*/ false, /*Quiet*/ true);
				}
			}
		}
	}
} // namespace StylyNetSyncEditor

#undef LOCTEXT_NAMESPACE
