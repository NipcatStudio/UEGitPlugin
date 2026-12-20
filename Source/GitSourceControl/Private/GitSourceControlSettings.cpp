// Copyright (c) 2014-2020 Sebastien Rombauts (sebastien.rombauts@gmail.com)
//
// Distributed under the MIT License (MIT) (See accompanying file LICENSE.txt
// or copy at http://opensource.org/licenses/MIT)

#include "GitSourceControlSettings.h"

#include "Misc/ConfigCacheIni.h"
#include "SourceControlHelpers.h"

namespace GitSettingsConstants
{

/** The section of the ini file we load our settings from */
static const FString SettingsSection = TEXT("GitSourceControl.GitSourceControlSettings");

}

void FGitSourceControlSettings::AdvanceLockSettingsGenerationLocked()
{
	++LockSettingsGeneration;
	if (LockSettingsGeneration == 0)
	{
		++LockSettingsGeneration;
	}
}

FString FGitSourceControlSettings::GetBinaryPath() const
{
	FScopeLock ScopeLock(&CriticalSection);
	return BinaryPath;
}

bool FGitSourceControlSettings::SetBinaryPath(const FString& InString)
{
	FScopeLock ScopeLock(&CriticalSection);
	const bool bChanged = (BinaryPath != InString);
	if(bChanged)
	{
		BinaryPath = InString;
	}
	return bChanged;
}

bool FGitSourceControlSettings::IsFileLockingDisabledByProject() const
{
	FScopeLock ScopeLock(&CriticalSection);
	return bFileLockingDisabledByProject;
}

/** Tell if using the Git LFS file Locking workflow */
bool FGitSourceControlSettings::IsUsingGitLfsLocking() const
{
	FScopeLock ScopeLock(&CriticalSection);
	return bUsingGitLfsLocking;
}

/** Configure the usage of Git LFS file Locking workflow */
bool FGitSourceControlSettings::SetUsingGitLfsLocking(const bool InUsingGitLfsLocking)
{
	FScopeLock ScopeLock(&CriticalSection);
	if (InUsingGitLfsLocking && bFileLockingDisabledByProject)
	{
		return false;
	}

	const bool bChanged = (bUsingGitLfsLocking != InUsingGitLfsLocking);
	bUsingGitLfsLocking = InUsingGitLfsLocking;
	if (bChanged)
	{
		AdvanceLockSettingsGenerationLocked();
	}
	return bChanged;
}

const FString FGitSourceControlSettings::GetLfsUserName() const
{
	FScopeLock ScopeLock(&CriticalSection);
	return LfsUserName; // Return a copy to be thread-safe
}

bool FGitSourceControlSettings::SetLfsUserName(const FString& InString)
{
	FScopeLock ScopeLock(&CriticalSection);
	const bool bChanged = (LfsUserName != InString);
	if (bChanged)
	{
		LfsUserName = InString;
		AdvanceLockSettingsGenerationLocked();
	}
	return bChanged;
}

FGitLockSettingsSnapshot FGitSourceControlSettings::GetLockSettingsSnapshot() const
{
	FScopeLock ScopeLock(&CriticalSection);
	FGitLockSettingsSnapshot Snapshot;
	Snapshot.Generation = LockSettingsGeneration;
	Snapshot.bUsingGitLfsLocking = bUsingGitLfsLocking;
	Snapshot.LfsUserName = LfsUserName;
	return Snapshot;
}

// This is called at startup nearly before anything else in our module: BinaryPath will then be used by the provider
void FGitSourceControlSettings::LoadSettings()
{
	FScopeLock ScopeLock(&CriticalSection);
	const FString& IniFile = SourceControlHelpers::GetSettingsIni();
	GConfig->GetString(*GitSettingsConstants::SettingsSection, TEXT("BinaryPath"), BinaryPath, IniFile);
	bFileLockingDisabledByProject = false;
	GConfig->GetBool(TEXT("GitSourceControl"), TEXT("DisableFileLocking"), bFileLockingDisabledByProject, GEngineIni);
	GConfig->GetBool(*GitSettingsConstants::SettingsSection, TEXT("UsingGitLfsLocking"), bUsingGitLfsLocking, IniFile);
	bUsingGitLfsLocking = !bFileLockingDisabledByProject && bUsingGitLfsLocking;
	GConfig->GetString(*GitSettingsConstants::SettingsSection, TEXT("LfsUserName"), LfsUserName, IniFile);
	AdvanceLockSettingsGenerationLocked();
}

void FGitSourceControlSettings::SaveSettings() const
{
	FScopeLock ScopeLock(&CriticalSection);
	const FString& IniFile = SourceControlHelpers::GetSettingsIni();
	GConfig->SetString(*GitSettingsConstants::SettingsSection, TEXT("BinaryPath"), *BinaryPath, IniFile);
	// 项目暂停文件锁时保留个人偏好。 Preserve user preferences while locking is suspended.
	if (!bFileLockingDisabledByProject)
	{
		GConfig->SetBool(*GitSettingsConstants::SettingsSection, TEXT("UsingGitLfsLocking"), bUsingGitLfsLocking, IniFile);
	}
	GConfig->SetString(*GitSettingsConstants::SettingsSection, TEXT("LfsUserName"), *LfsUserName, IniFile);
	GConfig->Flush(false, IniFile);
}
