// Copyright Nipcat Studio. Distributed under the MIT License.
#include "CoreMinimal.h"

#if PLATFORM_WINDOWS && WITH_EDITOR
#include "Async/Async.h"
#include "GitSourceControlModule.h"
#include "GitSourceControlUtils.h"
#include "ISourceControlModule.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/CoreDelegates.h"
#include "Misc/DelayedAutoRegister.h"
#include "Misc/FileHelper.h"
#include "Windows/WindowsHWrapper.h"
// 避免 Win32 宏污染 Unity 文件内的 UE 接口。 Do not leak the Win32 alias into unity peers.
#ifdef GetUserName
#undef GetUserName
#endif

namespace GitLfsReadOnlyMigration
{
// 仅用 Git 读取索引和工作区状态，不加载资产。 Never infer ownership by walking Content.
static bool Query(const FString& Git, const FString& Root, const TCHAR* Command, FString& Output)
{
	int32 Code = -1;
	FString Errors;
	Output.Reset();
	const FString Args = FString(TEXT("--no-optional-locks -c core.quotePath=false ")) + Command;
	return FPlatformProcess::ExecProcess(*Git, *Args, &Code, &Output, &Errors, *Root)
		&& Code == 0 && !Output.Contains(TEXT("\uFFFD"));
}

// 固定文件句柄后再检查路径、硬链接、类型与只读位。 Reject redirected paths and shared files.
static bool ClearReadOnly(const FString& Path, const WIN32_FILE_ATTRIBUTE_DATA& Before)
{
	HANDLE Handle = ::CreateFileW(*Path, FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES,
		FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
	if (Handle == INVALID_HANDLE_VALUE)
	{
		return false;
	}
	BY_HANDLE_FILE_INFORMATION Info{};
	WCHAR FinalPath[32768];
	const DWORD Length = ::GetFinalPathNameByHandleW(Handle, FinalPath, UE_ARRAY_COUNT(FinalPath), FILE_NAME_NORMALIZED);
	bool bOk = false;
	if (Length > 4 && Length < UE_ARRAY_COUNT(FinalPath) && FPaths::IsSamePath(Path, FinalPath + 4)
		&& ::GetFileInformationByHandle(Handle, &Info) && Info.nNumberOfLinks == 1
		&& Info.nFileSizeLow == Before.nFileSizeLow && Info.nFileSizeHigh == Before.nFileSizeHigh
		&& ::CompareFileTime(&Info.ftLastWriteTime, &Before.ftLastWriteTime) == 0
		&& ::CompareFileTime(&Info.ftCreationTime, &Before.ftCreationTime) == 0
		&& !(Info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)))
	{
		FILE_BASIC_INFO Basic{};
		Basic.FileAttributes = Info.dwFileAttributes & ~FILE_ATTRIBUTE_READONLY;
		if (!Basic.FileAttributes)
		{
			Basic.FileAttributes = FILE_ATTRIBUTE_NORMAL;
		}
		bOk = !(Info.dwFileAttributes & FILE_ATTRIBUTE_READONLY)
			|| ::SetFileInformationByHandle(Handle, FileBasicInfo, &Basic, sizeof(Basic));
	}
	::CloseHandle(Handle);
	return bOk;
}

// 每个 working tree 单独标记。 Fail closed on partial queries and retry incomplete passes next launch.
static bool Migrate(const FString& Git, const FString& Root)
{
	FString Output;
	if (!Query(Git, Root, TEXT("rev-parse --show-toplevel --absolute-git-dir"), Output))
	{
		return false;
	}
	TArray<FString> Lines;
	Output.ParseIntoArrayLines(Lines);
	if (Lines.Num() != 2 || !FPaths::IsSamePath(Lines[0], Root))
	{
		return false;
	}
	const FString Marker = Lines[1] / TEXT(".lfs_readonly_cleared_v1");
	if (FPaths::FileExists(Marker))
	{
		return true;
	}
	if (!Query(Git, Root, TEXT("config --file .lfsconfig --bool --get lfs.locksverify"), Output)
		|| Output.TrimStartAndEnd() != TEXT("false")
		|| !Query(Git, Root, TEXT("ls-files -v --stage -- \":(icase,attr:filter=lfs !lockable)*.uasset\" \":(icase,attr:filter=lfs !lockable)*.umap\""), Output))
	{
		return false;
	}
	Output.ParseIntoArrayLines(Lines);
	TMap<FString, WIN32_FILE_ATTRIBUTE_DATA> Candidates;
	for (const FString& Line : Lines)
	{
		// H 排除 assume-unchanged、skip-worktree、冲突及非普通文件。 Only stage-zero regular files.
		if (!Line.StartsWith(TEXT("H 100644 "), ESearchCase::CaseSensitive)
			&& !Line.StartsWith(TEXT("H 100755 "), ESearchCase::CaseSensitive))
		{
			continue;
		}
		FString Header, Name;
		if (!Line.Split(TEXT("\t"), &Header, &Name) || !Header.EndsWith(TEXT(" 0"))
			|| Name.StartsWith(TEXT("\"")) || !FPaths::IsRelative(Name) || Name.Contains(TEXT("../")))
		{
			return false;
		}
		WIN32_FILE_ATTRIBUTE_DATA Data{};
		if (::GetFileAttributesExW(*(Root / Name), GetFileExInfoStandard, &Data))
		{
			if (Data.dwFileAttributes & FILE_ATTRIBUTE_READONLY)
			{
				Candidates.Add(MoveTemp(Name), Data);
			}
		}
		else if (::GetLastError() != ERROR_FILE_NOT_FOUND && ::GetLastError() != ERROR_PATH_NOT_FOUND)
		{
			return false;
		}
	}
	TSet<FString> Dirty;
	if (!Candidates.IsEmpty())
	{
		if (!Query(Git, Root, TEXT("status --porcelain=v1 --no-renames -uno --ignore-submodules=all"), Output))
		{
			return false;
		}
		Output.ParseIntoArrayLines(Lines);
		for (const FString& Line : Lines)
		{
			if (Line.Len() < 4 || Line[2] != TEXT(' ') || Line[3] == TEXT('"'))
			{
				return false;
			}
			Dirty.Add(Line.Mid(3));
		}
	}
	bool bComplete = true;
	for (const auto& Entry : Candidates)
	{
		if (Dirty.Contains(Entry.Key) || !ClearReadOnly(Root / Entry.Key, Entry.Value))
		{
			bComplete = false;
		}
	}
	return bComplete && FFileHelper::SaveStringToFile(TEXT("v1\n"), *Marker, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
}

// 不依赖用户选择了哪个 Provider。 Run after module initialization even with source control disconnected.
static FDelayedAutoRegisterHelper RegisterMigration(EDelayedRegisterRunPhase::EndOfEngineInit, []
{
	if (!GIsEditor || IsRunningCommandlet() || IsRunningDedicatedServer())
	{
		return;
	}
	const auto& Settings = FGitSourceControlModule::Get().AccessSettings();
	if (!Settings.IsFileLockingDisabledByProject())
	{
		return;
	}
	TArray<FString> Submodules;
	GConfig->GetArray(TEXT("GitSourceControl"), TEXT("ReadOnlyMigrationSubmodules"), Submodules, GEngineIni);
	FString Project = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir());
	FPaths::NormalizeDirectoryName(Project);
	TArray<FString> Roots{Project};
	for (const FString& Submodule : Submodules)
	{
		if (FPaths::IsRelative(Submodule) && !Submodule.Contains(TEXT("..")) && !Submodule.IsEmpty())
		{
			FString Root = Project / Submodule;
			FPaths::NormalizeDirectoryName(Root);
			Roots.AddUnique(MoveTemp(Root));
		}
	}
	auto Work = Async(EAsyncExecution::Thread, [Git = Settings.GetBinaryPath(), Roots = MoveTemp(Roots)]() mutable
	{
		if (Git.IsEmpty() || !FPaths::FileExists(Git))
		{
			Git = GitSourceControlUtils::FindGitBinaryPath();
		}
		for (const FString& Root : Roots)
		{
			if (FPaths::FileExists(Root / TEXT(".git/.lfs_readonly_cleared_v1")))
			{
				continue;
			}
			if (Git.IsEmpty() || !Migrate(Git, Root))
			{
				UE_LOG(LogSourceControl, Log, TEXT("LFS read-only migration incomplete; retry on next startup: %s"), *Root);
			}
		}
	}).Share();
	FCoreDelegates::OnEnginePreExit.AddLambda([Work]() { Work.Wait(); });
});
}
#endif
