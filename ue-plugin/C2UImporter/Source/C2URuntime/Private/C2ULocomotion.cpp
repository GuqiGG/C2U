#include "C2ULocomotion.h"
#include "Misc/ScopeExit.h"
#include "C2UNativeLocomotionAsset.h"

#include "Containers/StringConv.h"
#include "Dom/JsonObject.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PlatformTime.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Misc/SecureHash.h"
#include "ReferenceSkeleton.h"
#include "Serialization/Archive.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "UObject/StrongObjectPtr.h"
#include "glTFRuntimeAnimationCurve.h"
#include "glTFRuntimeAsset.h"
#include "glTFRuntimeFunctionLibrary.h"

#include <cstring>

#if WITH_EDITOR && WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"
#endif

#if WITH_EDITOR
#include "Misc/Guid.h"
#if PLATFORM_WINDOWS
#include "Windows/WindowsHWrapper.h"
#else
#include <cstdio>
#endif
#endif

namespace C2U
{
FString GetLocomotionSourceDirectory()
{
	const FString LocalAppData = FPlatformMisc::GetEnvironmentVariable(TEXT("LOCALAPPDATA"));
	const FString Base = LocalAppData.IsEmpty() ? FPaths::ProjectSavedDir() : LocalAppData;
	return FPaths::ConvertRelativePathToFull(FPaths::Combine(Base, TEXT("C2U"), TEXT("locomotion")));
}

FString GetNativeLocomotionCachePath()
{
	return FPaths::ConvertRelativePathToFull(FPaths::Combine(FPaths::ProjectSavedDir(),
		TEXT("C2U"), TEXT("NativeLocomotion"), TEXT("locomotion.c2uloc")));
}

namespace
{
const FName RootMotionName(TEXT("root_motion"));
const FName PelvisName(TEXT("pelvis"));
const FName RifleName(TEXT("rifle"));
const FName PistolName(TEXT("pistol"));
const FName KnifeName(TEXT("knife"));
const FName WeaponPivotName(TEXT("wpnPivot"));
const FName WeaponName(TEXT("wpn"));
const FName IdleName(TEXT("idle"));
const FName CrouchIdleName(TEXT("idle_crouch"));
const FName DrawStandingName(TEXT("standing"));
const FName DrawCrouchedName(TEXT("crouched"));
const FName ThrowStandingName(TEXT("throw"));
const FName ThrowCrouchedName(TEXT("throw_crouch"));
// The clips lack a release event. Use the start of WPN_DISABLE_HAND_IK.
constexpr double StandingThrowRelease = 15.0 / 30.0;
constexpr double CrouchedThrowRelease = 16.0 / 30.0;
const FName SpineBaseName(TEXT("spine_0"));
const FName LandName(TEXT("land"));
const FName CrouchLandName(TEXT("land_crouch"));

// Original worldmodel locomotion graph coordinates in Source inches/second.
constexpr double WalkSpeed = 136.0 * 2.54;
constexpr double RunSpeed = 225.0 * 2.54;
constexpr double CrouchSpeed = 96.0 * 2.54;
constexpr int32 DirectionCount = 8;
const FName WalkClips[DirectionCount] = {
	TEXT("walk_n"), TEXT("walk_ne"), TEXT("walk_e"), TEXT("walk_se"),
	TEXT("walk_s"), TEXT("walk_sw"), TEXT("walk_w"), TEXT("walk_nw")
};
const FName RunClips[DirectionCount] = {
	TEXT("run_n"), TEXT("run_ne"), TEXT("run_e"), TEXT("run_se"),
	TEXT("run_s"), TEXT("run_sw"), TEXT("run_w"), TEXT("run_nw")
};
const FName CrouchClips[DirectionCount] = {
	TEXT("crouch_n"), TEXT("crouch_ne"), TEXT("crouch_e"), TEXT("crouch_se"),
	TEXT("crouch_s"), TEXT("crouch_sw"), TEXT("crouch_w"), TEXT("crouch_nw")
};

struct FClipTrack
{
	FName ParentName;
	FTransform Rest;
	TArray<FTransform> Frames;
};

struct FClip
{
	TMap<FName, FClipTrack> Tracks;
	float Duration = 0.0f;
	int32 FrameCount = 0;
};

struct FClipEntry
{
	FString Path;
	TUniquePtr<FClip> Clip;
	bool bLoadAttempted = false;
};

using FClipSet = TMap<FName, FClipEntry>;

bool IsAdditiveClip(FName Key)
{
	return Key == LandName || Key == CrouchLandName;
}

TUniquePtr<FClip> ReadClip(const FString& Path, bool bAdditive)
{
	const double PerfStart = FPlatformTime::Seconds();
	ON_SCOPE_EXIT { UE_LOG(LogTemp, Verbose, TEXT("[perf] %s %.0f ms %s"), TEXT("read locomotion clip"), (FPlatformTime::Seconds() - PerfStart) * 1000.0, *FPaths::GetCleanFilename(Path)); };
	FglTFRuntimeConfig Config;
	Config.TransformBaseType = EglTFRuntimeTransformBaseType::LeftHanded;
	TStrongObjectPtr<UglTFRuntimeAsset> Asset(UglTFRuntimeFunctionLibrary::glTFLoadAssetFromFilename(Path, false, Config));
	if (!Asset)
	{
		return nullptr;
	}

	FglTFRuntimeNode Root;
	if (!Asset->GetNodeByName(TEXT("root_motion"), Root) || !Root.Transform.IsValid())
	{
		return nullptr;
	}
	// Source2Viewer's standalone animation skeleton has a rotated root. The agent skin
	// has this basis folded into its root children. The actor already follows demo motion.
	const FTransform ClipRootBasis(Root.Transform.GetRotation());
	const TArray<FglTFRuntimeNode> Nodes = Asset->GetNodes();
	TMap<int32, TStrongObjectPtr<UglTFRuntimeAnimationCurve>> Curves;
	TUniquePtr<FClip> Clip = MakeUnique<FClip>();
	for (const FglTFRuntimeNode& Node : Nodes)
	{
		if (Node.Index == Root.Index || !Nodes.IsValidIndex(Node.ParentIndex))
		{
			continue;
		}
		TStrongObjectPtr<UglTFRuntimeAnimationCurve> Curve(Asset->LoadNodeAnimationCurve(Node.Index));
		if (Curve && Curve->glTFCurveAnimationIndex == 0)
		{
			Clip->Duration = FMath::Max(Clip->Duration, Curve->glTFCurveAnimationDuration);
			Curves.Add(Node.Index, MoveTemp(Curve));
		}
	}
	if (Asset->HasErrors() || !FMath::IsFinite(Clip->Duration) || Clip->Duration < 0.0f || Clip->Duration > 60.0f)
	{
		return nullptr;
	}

	// These vnmclip exports have at most one key per 30 Hz frame. Convert and cache
	// the samples once so replay does no glTF parsing or UObject evaluation per frame.
	Clip->FrameCount = Clip->Duration > 0.0f ? FMath::Max(1, FMath::RoundToInt(Clip->Duration * 30.0f)) + 1 : 1;
	for (const FglTFRuntimeNode& Node : Nodes)
	{
		const TStrongObjectPtr<UglTFRuntimeAnimationCurve>* Curve = Curves.Find(Node.Index);
		if (!Curve)
		{
			continue;
		}
		const FTransform ParentBasis = Node.ParentIndex == Root.Index ? ClipRootBasis : FTransform::Identity;
		FClipTrack Track;
		Track.ParentName = FName(*Nodes[Node.ParentIndex].Name);
		Track.Rest = Node.Transform * ParentBasis;
		Track.Frames.Reserve(Clip->FrameCount);
		if (!Track.Rest.IsValid())
		{
			return nullptr;
		}
		for (int32 Frame = 0; Frame < Clip->FrameCount; ++Frame)
		{
			const float Time = Frame * Clip->Duration / FMath::Max(1, Clip->FrameCount - 1);
			FTransform Sample = (*Curve)->GetTransformValue(Time);
			if (bAdditive)
			{
				// Additive translations are parent-relative, rotations are bone-relative.
				Sample.SetLocation(ParentBasis.TransformVector(Sample.GetLocation()));
			}
			else
			{
				Sample = Sample * ParentBasis;
			}
			if (!Sample.IsValid())
			{
				return nullptr;
			}
			Track.Frames.Add(Sample);
		}
		Clip->Tracks.Add(FName(*Node.Name), MoveTemp(Track));
	}
	return Clip->Tracks.Contains(PelvisName) ? MoveTemp(Clip) : nullptr;
}

using FClipGroups = TMap<FName, FClipSet>;

constexpr uint32 NativeMagic = 0x4C553243; // C2UL
constexpr uint32 NativeVersion = 1;
constexpr int32 MaxGroups = 256;
constexpr int32 MaxClipsPerGroup = 256;
constexpr int32 MaxTracksPerClip = 1024;
constexpr int32 MaxFramesPerClip = 1801;
constexpr int64 MaxManifestBytes = 4 * 1024 * 1024;
constexpr int64 MaxArchiveBytes = 512 * 1024 * 1024;
constexpr int64 TransformBytes = 10 * sizeof(double);

bool ReadManifestBytes(const FString& ManifestPath, TArray<uint8>& Bytes)
{
	const int64 Size = IFileManager::Get().FileSize(*ManifestPath);
	return Size > 0 && Size <= MaxManifestBytes && FFileHelper::LoadFileToArray(Bytes, *ManifestPath)
		&& Bytes.Num() > 0 && Bytes.Num() <= MaxManifestBytes;
}

bool ReadSet(const TSharedPtr<FJsonObject>& Json, const FString& Directory, FClipSet& Set)
{
	bool bValid = true;
	for (const auto& Pair : Json->Values)
	{
		FString RelativePath;
		if (!Pair.Value->TryGetString(RelativePath) || RelativePath.IsEmpty() || !FPaths::IsRelative(RelativePath))
		{
			bValid = false;
			continue;
		}
		FString ClipPath = FPaths::Combine(Directory, RelativePath);
		FPaths::NormalizeFilename(ClipPath);
		if (!FPaths::CollapseRelativeDirectories(ClipPath) || !FPaths::IsUnderDirectory(ClipPath, Directory))
		{
			bValid = false;
			continue;
		}
		Set.FindOrAdd(FName(*Pair.Key)).Path = MoveTemp(ClipPath);
	}
	return bValid;
}

bool ParseManifest(const TArray<uint8>& Bytes, const FString& Directory, FClipGroups& Sets, FClipGroups& Draws)
{
	FString Text;
	FFileHelper::BufferToString(Text, Bytes.GetData(), Bytes.Num());
	TSharedPtr<FJsonObject> Manifest;
	double Version = 0;
	const TSharedPtr<FJsonObject>* JsonSets = nullptr;
	if (!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Manifest) || !Manifest
		|| !Manifest->TryGetNumberField(TEXT("version"), Version) || (Version != 1 && Version != 2 && Version != 3)
		|| !Manifest->TryGetObjectField(TEXT("sets"), JsonSets))
	{
		return false;
	}

	bool bValid = true;
	for (const TCHAR* SetName : {TEXT("rifle"), TEXT("pistol"), TEXT("knife")})
	{
		const TSharedPtr<FJsonObject>* JsonSet = nullptr;
		if ((*JsonSets)->TryGetObjectField(SetName, JsonSet))
		{
			bValid = ReadSet(*JsonSet, Directory, Sets.FindOrAdd(FName(SetName))) && bValid;
		}
	}
	const TSharedPtr<FJsonObject>* JsonDraws = nullptr;
	if (Version >= 2 && Manifest->TryGetObjectField(TEXT("draws"), JsonDraws))
	{
		for (const auto& Pair : (*JsonDraws)->Values)
		{
			const TSharedPtr<FJsonObject>* JsonDraw = nullptr;
			if (Pair.Value->TryGetObject(JsonDraw))
			{
				bValid = ReadSet(*JsonDraw, Directory, Draws.FindOrAdd(FName(*Pair.Key))) && bValid;
			}
			else
			{
				bValid = false;
			}
		}
	}
	return bValid;
}

bool SerializeName(FArchive& Archive, FName& Name)
{
	if (Archive.IsSaving())
	{
		const FString Text = Name.ToString();
		const FTCHARToUTF8 Utf8(*Text);
		int32 Length = Utf8.Length();
		Archive << Length;
		Archive.Serialize(const_cast<void*>(static_cast<const void*>(Utf8.Get())), Length);
		return !Name.IsNone() && !Archive.IsError();
	}

	int32 Length = 0;
	Archive << Length;
	if (Archive.IsError() || Length <= 0 || Length >= NAME_SIZE * 4 || Length > Archive.TotalSize() - Archive.Tell())
	{
		return false;
	}
	UTF8CHAR Bytes[NAME_SIZE * 4];
	Archive.Serialize(Bytes, Length);
	if (Archive.IsError() || std::memchr(Bytes, 0, Length))
	{
		return false;
	}
	Bytes[Length] = 0;
	const FUTF8ToTCHAR Text(Bytes);
	if (Text.Length() <= 0 || Text.Length() >= NAME_SIZE)
	{
		return false;
	}
	Name = FName(Text.Get());
	return !Name.IsNone();
}

bool SerializeTransform(FArchive& Archive, FTransform& Transform)
{
	FQuat Rotation = Transform.GetRotation();
	FVector Translation = Transform.GetTranslation();
	FVector Scale = Transform.GetScale3D();
	// Explicit doubles preserve the converted UE5 transforms across archive versions.
	Archive << Rotation.X << Rotation.Y << Rotation.Z << Rotation.W;
	Archive << Translation.X << Translation.Y << Translation.Z;
	Archive << Scale.X << Scale.Y << Scale.Z;
	if (Archive.IsError() || Rotation.ContainsNaN() || Translation.ContainsNaN() || Scale.ContainsNaN())
	{
		return false;
	}
	if (Archive.IsLoading())
	{
		Transform = FTransform(Rotation, Translation, Scale);
	}
	return Transform.IsValid();
}

bool SerializeClip(FArchive& Archive, FClip& Clip)
{
	Archive << Clip.Duration << Clip.FrameCount;
	int32 TrackCount = Clip.Tracks.Num();
	Archive << TrackCount;
	if (Archive.IsError() || !FMath::IsFinite(Clip.Duration) || Clip.Duration < 0.0f || Clip.Duration > 60.0f
		|| Clip.FrameCount <= 0 || Clip.FrameCount > MaxFramesPerClip || TrackCount <= 0 || TrackCount > MaxTracksPerClip)
	{
		return false;
	}

	if (Archive.IsSaving())
	{
		for (auto& Pair : Clip.Tracks)
		{
			FName Bone = Pair.Key;
			FClipTrack& Track = Pair.Value;
			if (Track.Frames.Num() != Clip.FrameCount || !SerializeName(Archive, Bone)
				|| !SerializeName(Archive, Track.ParentName) || !SerializeTransform(Archive, Track.Rest))
			{
				return false;
			}
			for (FTransform& Frame : Track.Frames)
			{
				if (!SerializeTransform(Archive, Frame))
				{
					return false;
				}
			}
		}
	}
	else
	{
		const int64 TrackTransformBytes = (Clip.FrameCount + 1) * TransformBytes;
		if (TrackCount * TrackTransformBytes > Archive.TotalSize() - Archive.Tell())
		{
			return false;
		}
		for (int32 Index = 0; Index < TrackCount; ++Index)
		{
			FName Bone;
			FClipTrack Track{NAME_None, FTransform::Identity, {}};
			if (!SerializeName(Archive, Bone) || Clip.Tracks.Contains(Bone) || !SerializeName(Archive, Track.ParentName)
				|| !SerializeTransform(Archive, Track.Rest) || Clip.FrameCount * TransformBytes > Archive.TotalSize() - Archive.Tell())
			{
				return false;
			}
			Track.Frames.Init(FTransform::Identity, Clip.FrameCount);
			for (FTransform& Frame : Track.Frames)
			{
				if (!SerializeTransform(Archive, Frame))
				{
					return false;
				}
			}
			Clip.Tracks.Add(Bone, MoveTemp(Track));
		}
	}
	return Clip.Tracks.Contains(PelvisName);
}

bool SerializeGroups(FArchive& Archive, FClipGroups& Groups, int32& OutClipCount)
{
	int32 GroupCount = Groups.Num();
	Archive << GroupCount;
	if (Archive.IsError() || GroupCount < 0 || GroupCount > MaxGroups)
	{
		return false;
	}
	if (Archive.IsSaving())
	{
		for (auto& Group : Groups)
		{
			FName GroupName = Group.Key;
			if (!SerializeName(Archive, GroupName))
			{
				return false;
			}
			int32 ClipCount = Group.Value.Num();
			Archive << ClipCount;
			if (ClipCount > MaxClipsPerGroup)
			{
				return false;
			}
			for (auto& Pair : Group.Value)
			{
				FName Key = Pair.Key;
				if (!Pair.Value.Clip || !SerializeName(Archive, Key) || !SerializeClip(Archive, *Pair.Value.Clip))
				{
					return false;
				}
				++OutClipCount;
			}
		}
		return !Archive.IsError();
	}

	for (int32 GroupIndex = 0; GroupIndex < GroupCount; ++GroupIndex)
	{
		FName GroupName;
		if (!SerializeName(Archive, GroupName) || Groups.Contains(GroupName))
		{
			return false;
		}
		int32 ClipCount = 0;
		Archive << ClipCount;
		if (Archive.IsError() || ClipCount < 0 || ClipCount > MaxClipsPerGroup)
		{
			return false;
		}
		FClipSet& Group = Groups.Add(GroupName);
		for (int32 ClipIndex = 0; ClipIndex < ClipCount; ++ClipIndex)
		{
			FName Key;
			if (!SerializeName(Archive, Key) || Group.Contains(Key))
			{
				return false;
			}
			FClipEntry& Entry = Group.Add(Key);
			Entry.bLoadAttempted = true;
			Entry.Clip = MakeUnique<FClip>();
			if (!SerializeClip(Archive, *Entry.Clip))
			{
				return false;
			}
			++OutClipCount;
		}
	}
	return true;
}

bool SerializeNativeHeader(FArchive& Archive, FSHAHash& ManifestHash)
{
	uint32 Magic = NativeMagic;
	uint32 Version = NativeVersion;
	Archive << Magic << Version;
	Archive.Serialize(ManifestHash.Hash, sizeof(ManifestHash.Hash));
	return !Archive.IsError() && Magic == NativeMagic && Version == NativeVersion;
}

bool ReadNativeCache(const FString& Path, const FSHAHash* ExpectedManifestHash, FClipGroups& Sets, FClipGroups& Draws)
{
	TUniquePtr<FArchive> File(IFileManager::Get().CreateFileReader(*Path, FILEREAD_Silent));
	if (!File || File->TotalSize() <= 0 || File->TotalSize() > MaxArchiveBytes)
	{
		return false;
	}
	FSHAHash ManifestHash;
	FClipGroups NativeSets;
	FClipGroups NativeDraws;
	int32 SetClips = 0;
	int32 DrawClips = 0;
	if (!SerializeNativeHeader(*File, ManifestHash) || (ExpectedManifestHash && ManifestHash != *ExpectedManifestHash)
		|| !SerializeGroups(*File, NativeSets, SetClips) || SetClips == 0 || !SerializeGroups(*File, NativeDraws, DrawClips)
		|| File->IsError() || File->Tell() != File->TotalSize())
	{
		return false;
	}
	Sets = MoveTemp(NativeSets);
	Draws = MoveTemp(NativeDraws);
	return true;
}

class FLocomotionCache
{
public:
	FClipSet* FindSet(FName WeaponSet)
	{
		const double Now = FPlatformTime::Seconds();
		if (Now >= NextManifestCheck)
		{
			NextManifestCheck = Now + 2.0;
			IFileManager& Files = IFileManager::Get();
			const FDateTime CurrentManifest = Files.GetTimeStamp(*ManifestPath);
			const FDateTime CurrentNative = Files.GetTimeStamp(*NativePath);
			if (!bReadManifest || CurrentManifest != ManifestTimestamp || CurrentNative != NativeTimestamp)
			{
				bReadManifest = true;
				ManifestTimestamp = CurrentManifest;
				NativeTimestamp = CurrentNative;
				Reload();
			}
		}
		return Sets.Find(WeaponSet == PistolName || WeaponSet == KnifeName ? WeaponSet : RifleName);
	}

	FClipSet* FindDraw(FName Weapon)
	{
		if (Weapon.IsNone())
		{
			return nullptr;
		}
		FString Key = Weapon.ToString();
		Key.RemoveFromStart(TEXT("weapon_"), ESearchCase::IgnoreCase);
		// Grenades share one worldmodel deploy, except for the Molotov.
		if (Key.Equals(TEXT("hegrenade"), ESearchCase::IgnoreCase)
			|| Key.Equals(TEXT("flashbang"), ESearchCase::IgnoreCase)
			|| Key.Equals(TEXT("smokegrenade"), ESearchCase::IgnoreCase)
			|| Key.Equals(TEXT("incgrenade"), ESearchCase::IgnoreCase)
			|| Key.Equals(TEXT("decoy"), ESearchCase::IgnoreCase))
		{
			Key = TEXT("grenade");
		}
		return Draws.Find(FName(*Key));
	}

private:
	void Reload()
	{
		Sets.Reset();
		Draws.Reset();
		TArray<uint8> ManifestBytes;
		if (ReadManifestBytes(ManifestPath, ManifestBytes))
		{
			const FSHAHash Hash = FSHA1::HashBuffer(ManifestBytes.GetData(), ManifestBytes.Num());
			if (!ReadNativeCache(NativePath, &Hash, Sets, Draws))
			{
				ParseManifest(ManifestBytes, Directory, Sets, Draws);
			}
		}
		else if (!IFileManager::Get().FileExists(*ManifestPath))
		{
			// A pre-baked cache can run without the glTF export or its source manifest.
			ReadNativeCache(NativePath, nullptr, Sets, Draws);
		}
	}

	const FString Directory = GetLocomotionSourceDirectory();
	const FString ManifestPath = FPaths::Combine(Directory, TEXT("manifest.json"));
	const FString NativePath = GetNativeLocomotionCachePath();
	FClipGroups Sets;
	FClipGroups Draws;
	FDateTime ManifestTimestamp;
	FDateTime NativeTimestamp;
	double NextManifestCheck = 0.0;
	bool bReadManifest = false;
};

struct FWeightedClip
{
	const FClip* Clip;
	int32 Frame;
	float FrameAlpha;
	float Weight;
};

using FBlend = TArray<FWeightedClip, TInlineAllocator<8>>;

const FClip* FindClip(FClipSet& Set, FName Key)
{
	FClipEntry* Entry = Set.Find(Key);
	if (!Entry)
	{
		return nullptr;
	}
	if (!Entry->bLoadAttempted)
	{
		Entry->bLoadAttempted = true;
		Entry->Clip = ReadClip(Entry->Path, IsAdditiveClip(Key));
	}
	return Entry->Clip.Get();
}

void AddFrameSample(FBlend& Blend, const FClip& Clip, double Weight, double Progress)
{
	const double FrameTime = Progress * (Clip.FrameCount - 1);
	const int32 Frame = FMath::FloorToInt32(FrameTime);
	Blend.Add({&Clip, Frame, static_cast<float>(FrameTime - Frame), static_cast<float>(Weight)});
}

void AddClip(FBlend& Blend, FClipSet& Set, FName Key, double Weight, double Phase, double TimeSeconds, bool bIdle)
{
	if (Weight <= UE_SMALL_NUMBER)
	{
		return;
	}
	const FClip* Found = FindClip(Set, Key);
	if (!Found)
	{
		return;
	}
	const FClip& Clip = *Found;
	double Clock = Phase;
	if (bIdle)
	{
		Clock = Clip.Duration > 0.0f ? FMath::Fmod(TimeSeconds, static_cast<double>(Clip.Duration)) / Clip.Duration : 0.0;
	}
	AddFrameSample(Blend, Clip, Weight, Clock - FMath::FloorToDouble(Clock));
}

void AddDrawClip(FBlend& Blend, FClipSet& Set, FName Key, double Weight, double Age)
{
	if (Weight <= UE_SMALL_NUMBER)
	{
		return;
	}
	const FClip* Clip = FindClip(Set, Key);
	if (!Clip || Age >= Clip->Duration)
	{
		return;
	}
	// Sample the one-shot in replay seconds. Blend back to the current gait near its end.
	const double Fade = FMath::Min(0.15, static_cast<double>(Clip->Duration) * 0.25);
	const double Alpha = FMath::SmoothStep(0.0, Fade, Clip->Duration - Age);
	AddFrameSample(Blend, *Clip, Weight * Alpha, Age / Clip->Duration);
}

void AddThrowClips(FBlend& Blend, FClipSet& Set, double Crouch, double Age, bool bPlant)
{
	const FClip* Standing = FindClip(Set, ThrowStandingName);
	const FClip* Crouched = FindClip(Set, ThrowCrouchedName);
	const auto AddThrow = [&Blend, Age](const FClip* Clip, double StanceWeight, double ReleaseTime)
	{
		const double ClipTime = Age + ReleaseTime;
		if (!Clip || ClipTime < 0.0 || ClipTime >= Clip->Duration || StanceWeight <= UE_SMALL_NUMBER)
		{
			return;
		}
		const double FadeIn = FMath::Min(0.05, Clip->Duration * 0.25);
		const double FadeOut = FMath::Min(0.15, Clip->Duration * 0.25);
		const double Weight = StanceWeight * FMath::SmoothStep(0.0, FadeIn, ClipTime)
			* FMath::SmoothStep(0.0, FadeOut, Clip->Duration - ClipTime);
		if (Weight > UE_SMALL_NUMBER)
		{
			AddFrameSample(Blend, *Clip, Weight, ClipTime / Clip->Duration);
		}
	};
	AddThrow(Standing, Crouched ? 1.0 - Crouch : 1.0, bPlant ? 0.0 : StandingThrowRelease);
	AddThrow(Crouched, Standing ? Crouch : 1.0, bPlant ? 0.0 : CrouchedThrowRelease);
}

void AddDirectionalClips(FBlend& Blend, FClipSet& Set, const FName (&Keys)[DirectionCount],
	double Direction, double Weight, double Phase)
{
	if (Weight <= UE_SMALL_NUMBER)
	{
		return;
	}
	const int32 Sector = FMath::FloorToInt32(Direction);
	const double Alpha = Direction - Sector;
	AddClip(Blend, Set, Keys[Sector % DirectionCount], Weight * (1.0 - Alpha), Phase, 0.0, false);
	AddClip(Blend, Set, Keys[(Sector + 1) % DirectionCount], Weight * Alpha, Phase, 0.0, false);
}

void AddTimedClip(FBlend& Blend, FClipSet& Set, FName Key, double Weight, double Seconds)
{
	if (Weight > UE_SMALL_NUMBER)
	{
		if (const FClip* Clip = FindClip(Set, Key))
		{
			const double Progress = Clip->Duration > 0.0f ? FMath::Clamp(Seconds / Clip->Duration, 0.0, 1.0) : 0.0;
			AddFrameSample(Blend, *Clip, Weight, Progress);
		}
	}
}

void AddAirClips(FBlend& Blend, FClipSet& Set, const FVector2D& Velocity, double Weight,
	double Crouch, bool bJump, double Seconds)
{
	// The original 2D graph has a diamond of N/E/S/W clips around a stationary clip.
	static const FName Keys[2][2][5] = {
		{
			{TEXT("inair_stand"), TEXT("inair_n"), TEXT("inair_e"), TEXT("inair_s"), TEXT("inair_w")},
			{TEXT("inair_crouch_stand"), TEXT("inair_crouch_n"), TEXT("inair_crouch_e"), TEXT("inair_crouch_s"), TEXT("inair_crouch_w")}
		},
		{
			{TEXT("jump_stand"), TEXT("jump_n"), TEXT("jump_e"), TEXT("jump_s"), TEXT("jump_w")},
			{TEXT("jump_crouch_stand"), TEXT("jump_crouch_n"), TEXT("jump_crouch_e"), TEXT("jump_crouch_s"), TEXT("jump_crouch_w")}
		}
	};
	const double X = FMath::Abs(Velocity.X);
	const double Y = FMath::Abs(Velocity.Y);
	for (int32 Stance = 0; Stance < 2; ++Stance)
	{
		const double StanceWeight = Weight * (Stance ? Crouch : 1.0 - Crouch);
		const double Denominator = FMath::Max(X + Y, Stance ? CrouchSpeed : RunSpeed);
		const FName (&Clips)[5] = Keys[bJump ? 1 : 0][Stance];
		AddTimedClip(Blend, Set, Clips[0], StanceWeight * (1.0 - (X + Y) / Denominator), Seconds);
		AddTimedClip(Blend, Set, Clips[Velocity.X >= 0.0 ? 1 : 3], StanceWeight * X / Denominator, Seconds);
		AddTimedClip(Blend, Set, Clips[Velocity.Y >= 0.0 ? 2 : 4], StanceWeight * Y / Denominator, Seconds);
	}
}

void AddTurnClips(FBlend& Blend, FClipSet& Set, const FLocomotionState& State, double Speed, double Crouch)
{
	// The replay infers a discrete turn. Fit one cycle of the graph's large-turn loop
	// to that window rather than allowing the loop to retrigger after the turn ends.
	constexpr double Window = 0.55;
	if (!FMath::IsFinite(State.TurnAge) || State.TurnAge < 0.0 || State.TurnAge >= Window
		|| !FMath::IsFinite(State.TurnDegrees))
	{
		return;
	}
	const double Angle = FMath::Abs(State.TurnDegrees);
	const double Weight = FMath::SmoothStep(8.0, 23.0, Angle) * (1.0 - FMath::SmoothStep(12.0, 45.0, Speed))
		* FMath::SmoothStep(0.0, 0.06, State.TurnAge) * FMath::SmoothStep(0.0, 0.11, Window - State.TurnAge);
	if (Weight <= UE_SMALL_NUMBER)
	{
		return;
	}
	const bool bLoop = Angle > 45.0;
	static constexpr double SmallAngles[] = {23.0, 34.0, 45.0};
	static constexpr double LargeAngles[] = {45.0, 90.0, 180.0};
	const double* Points = bLoop ? LargeAngles : SmallAngles;
	const int32 Lo = Angle > Points[1] ? 1 : 0;
	const double Mix = FMath::Clamp((Angle - Points[Lo]) / (Points[Lo + 1] - Points[Lo]), 0.0, 1.0);
	static const TCHAR* SmallKeys[] = {TEXT("23"), TEXT("34"), TEXT("45")};
	static const TCHAR* LargeKeys[] = {TEXT("loop_45"), TEXT("loop_90"), TEXT("loop_180")};
	const TCHAR* Side = State.TurnDegrees > 0.0f ? TEXT("right") : TEXT("left");
	for (int32 Stance = 0; Stance < 2; ++Stance)
	{
		for (int32 I = 0; I < 2; ++I)
		{
			const double ClipWeight = Weight * (Stance ? Crouch : 1.0 - Crouch) * (I ? Mix : 1.0 - Mix);
			if (ClipWeight <= UE_SMALL_NUMBER)
			{
				continue;
			}
			const TCHAR* Kind = (bLoop ? LargeKeys : SmallKeys)[Lo + I];
			const FName Key(*FString::Printf(TEXT("turn_%s_%s%s"), Side, Kind, Stance ? TEXT("_crouch") : TEXT("")));
			if (const FClip* Clip = FindClip(Set, Key))
			{
				AddFrameSample(Blend, *Clip, ClipWeight, State.TurnAge / Window);
			}
		}
	}
}

FTransform InterpolateTrack(const FClipTrack& Track, const FWeightedClip& Input)
{
	FTransform Sample;
	const int32 NextFrame = FMath::Min(Input.Frame + 1, Track.Frames.Num() - 1);
	Sample.Blend(Track.Frames[Input.Frame], Track.Frames[NextFrame], Input.FrameAlpha);
	return Sample;
}

FTransform ApplyTrack(const FClipTrack& Track, const FWeightedClip& Input, const FTransform& Ref,
	const FTransform& RootInverse, bool bRootChild, bool bWeaponSocket)
{
	FTransform Sample = InterpolateTrack(Track, Input);
	FTransform Rest = Track.Rest;
	if (bRootChild)
	{
		Sample = Sample * RootInverse;
		Rest = Rest * RootInverse;
	}
	if (bWeaponSocket)
	{
		// The unanimated agent collapses the wpn socket to the model origin. These
		// non-deforming sockets carry the worldmodel's authored placement directly.
		return Sample;
	}
	return FTransform((Sample.GetRotation() * Rest.GetRotation().Inverse() * Ref.GetRotation()).GetNormalized(),
		Ref.GetLocation() + Sample.GetLocation() - Rest.GetLocation(), Ref.GetScale3D());
}

float BlendTracks(const FBlend& Blend, FName BoneName, FName ParentName, const FTransform& Ref,
	const FTransform& RootInverse, bool bRootChild, bool bWeaponSocket, FTransform& Output)
{
	float SumWeight = 0.0f;
	for (const FWeightedClip& Input : Blend)
	{
		const FClipTrack* Track = Input.Clip->Tracks.Find(BoneName);
		if (Input.Weight <= UE_SMALL_NUMBER || !Track || Track->ParentName != ParentName)
		{
			continue;
		}
		const FTransform Pose = ApplyTrack(*Track, Input, Ref, RootInverse, bRootChild, bWeaponSocket);
		SumWeight += Input.Weight;
		if (SumWeight == Input.Weight)
		{
			Output = Pose;
		}
		else
		{
			Output.BlendWith(Pose, Input.Weight / SumWeight);
		}
	}
	return SumWeight;
}

void ApplyLanding(const FBlend& Blend, FName BoneName, FName ParentName,
	const FTransform& RootInverse, bool bRootChild, FTransform& Output)
{
	FVector Translation = FVector::ZeroVector;
	FQuat Rotation = FQuat::Identity;
	float SumWeight = 0.0f;
	for (const FWeightedClip& Input : Blend)
	{
		const FClipTrack* Track = Input.Clip->Tracks.Find(BoneName);
		if (Input.Weight <= UE_SMALL_NUMBER || !Track || Track->ParentName != ParentName)
		{
			continue;
		}
		const FTransform Sample = InterpolateTrack(*Track, Input);
		Translation += Sample.GetLocation() * Input.Weight;
		SumWeight += Input.Weight;
		Rotation = FQuat::Slerp(Rotation, Sample.GetRotation(), Input.Weight / SumWeight);
	}
	if (SumWeight > UE_SMALL_NUMBER)
	{
		// The worldmodel landing clip is a local additive; never replace the gait or wpn socket.
		Output.AddToTranslation(bRootChild ? RootInverse.TransformVector(Translation) : Translation);
		const FQuat Delta = FQuat::Slerp(FQuat::Identity, Rotation, FMath::Min(1.0f, SumWeight));
		Output.SetRotation((Output.GetRotation() * Delta).GetNormalized());
	}
}

bool IsUpperBody(const FReferenceSkeleton& Skeleton, int32 BoneIndex)
{
	// The original UpperBody mask covers the spine branch and authored weapon tracks.
	for (; BoneIndex != INDEX_NONE; BoneIndex = Skeleton.GetParentIndex(BoneIndex))
	{
		const FName BoneName = Skeleton.GetBoneName(BoneIndex);
		if (BoneName == SpineBaseName || BoneName == WeaponPivotName || BoneName == WeaponName)
		{
			return true;
		}
	}
	return false;
}
}

#if WITH_EDITOR
bool BakeNativeLocomotion(const FString& SourceDirectory, const FString& OutputFile,
	FString& OutError, int32* OutClipCount)
{
	check(IsInGameThread());
	OutError.Reset();
	if (OutClipCount)
	{
		*OutClipCount = 0;
	}

	const FString Directory = SourceDirectory.IsEmpty() ? GetLocomotionSourceDirectory()
		: FPaths::ConvertRelativePathToFull(SourceDirectory);
	const FString Path = OutputFile.IsEmpty() ? GetNativeLocomotionCachePath()
		: FPaths::ConvertRelativePathToFull(OutputFile);
	const FString ManifestPath = FPaths::Combine(Directory, TEXT("manifest.json"));
	TArray<uint8> ManifestBytes;
	FClipGroups Sets;
	FClipGroups Draws;
	if (!ReadManifestBytes(ManifestPath, ManifestBytes) || !ParseManifest(ManifestBytes, Directory, Sets, Draws))
	{
		OutError = TEXT("Unable to read the locomotion export manifest: ") + ManifestPath;
		return false;
	}

	const FClipSet* Rifle = Sets.Find(RifleName);
	if (!Rifle || !Rifle->Contains(IdleName))
	{
		OutError = TEXT("The locomotion export is missing the rifle idle clip: ") + ManifestPath;
		return false;
	}
	for (FClipGroups* Groups : {&Sets, &Draws})
	{
		for (auto& Group : *Groups)
		{
			for (auto& Pair : Group.Value)
			{
				FClipEntry& Entry = Pair.Value;
				Entry.Clip = ReadClip(Entry.Path, IsAdditiveClip(Pair.Key));
				if (!Entry.Clip)
				{
					OutError = TEXT("Unable to convert the locomotion clip: ") + Entry.Path;
					return false;
				}
			}
		}
	}

	IFileManager& Files = IFileManager::Get();
	if (!Files.MakeDirectory(*FPaths::GetPath(Path), true))
	{
		OutError = TEXT("Unable to create the native locomotion cache directory: ") + FPaths::GetPath(Path);
		return false;
	}
	const FString TempPath = Path + TEXT(".") + FGuid::NewGuid().ToString(EGuidFormats::Digits) + TEXT(".tmp");
	TUniquePtr<FArchive> File(Files.CreateFileWriter(*TempPath, FILEWRITE_Silent));
	if (!File)
	{
		OutError = TEXT("Unable to open the native locomotion cache for writing: ") + TempPath;
		return false;
	}
	FSHAHash Hash = FSHA1::HashBuffer(ManifestBytes.GetData(), ManifestBytes.Num());
	int32 ClipCount = 0;
	const bool bWritten = SerializeNativeHeader(*File, Hash) && SerializeGroups(*File, Sets, ClipCount)
		&& SerializeGroups(*File, Draws, ClipCount) && File->Tell() <= MaxArchiveBytes;
	const bool bClosed = File->Close();
	File.Reset();
	if (!bWritten || !bClosed)
	{
		Files.Delete(*TempPath, false, false, true);
		OutError = TEXT("Unable to write the native locomotion cache: ") + Path;
		return false;
	}

	// Replace atomically on the same volume so a reader always sees a complete archive.
#if PLATFORM_WINDOWS
	FString PlatformTempPath = TempPath;
	FString PlatformPath = Path;
	FPaths::MakePlatformFilename(PlatformTempPath);
	FPaths::MakePlatformFilename(PlatformPath);
	const bool bPublished = !!::MoveFileExW(*PlatformTempPath, *PlatformPath,
		MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
#else
	const bool bPublished = std::rename(TCHAR_TO_UTF8(*TempPath), TCHAR_TO_UTF8(*Path)) == 0;
#endif
	if (!bPublished)
	{
		Files.Delete(*TempPath, false, false, true);
		OutError = TEXT("Unable to publish the native locomotion cache: ") + Path;
		return false;
	}
	if (OutClipCount)
	{
		*OutClipCount = ClipCount;
	}
	return true;
}
#endif

bool SampleLocomotion(const FReferenceSkeleton& Skeleton, const FLocomotionState& State,
	TArray<FTransform>& OutLocal, float* OutLeftDrawWeight, float* OutThrowWeight)
{
	if (OutLeftDrawWeight)
	{
		*OutLeftDrawWeight = 0.0f;
	}
	if (OutThrowWeight)
	{
		*OutThrowWeight = 0.0f;
	}
	if (!FMath::IsFinite(State.LocalVelocity.X) || !FMath::IsFinite(State.LocalVelocity.Y)
		|| !FMath::IsFinite(State.CrouchAlpha) || !FMath::IsFinite(State.Phase) || !FMath::IsFinite(State.TimeSeconds))
	{
		return false;
	}
	const int32 RootIndex = Skeleton.FindBoneIndex(RootMotionName);
	const int32 PelvisIndex = Skeleton.FindBoneIndex(PelvisName);
	if (RootIndex == INDEX_NONE || PelvisIndex == INDEX_NONE || Skeleton.GetParentIndex(PelvisIndex) != RootIndex)
	{
		return false;
	}
	check(IsInGameThread());
	static FLocomotionCache Cache;
	FClipSet* Set = Cache.FindSet(State.WeaponSet);
	if (!Set)
	{
		return false;
	}

	const double Speed = State.LocalVelocity.Size();
	if (!FMath::IsFinite(Speed))
	{
		return false;
	}
	// In the Source graph east occupies negative Y. It is positive Y in UE.
	const double Heading = FMath::Atan2(State.LocalVelocity.Y, State.LocalVelocity.X) * (4.0 / UE_DOUBLE_PI);
	const double Direction = Heading < 0.0 ? Heading + DirectionCount : Heading;
	const double Crouch = FMath::Clamp(static_cast<double>(State.CrouchAlpha), 0.0, 1.0);
	const double StandingMove = FMath::SmoothStep(0.0, WalkSpeed, Speed);
	const double Running = FMath::SmoothStep(WalkSpeed, RunSpeed, Speed);
	const double CrouchMove = FMath::SmoothStep(0.0, CrouchSpeed, Speed);

	FBlend Blend;
	FBlend TurnBlend;
	FBlend LandBlend;
	if (State.bInAir)
	{
		const bool bHasAirAge = FMath::IsFinite(State.AirAge) && State.AirAge >= 0.0;
		const double AirAge = bHasAirAge ? State.AirAge : 0.25;
		// An upward impulse at takeoff selects Jump; stepping off a ledge uses InAir.
		// Use the current vertical speed as a proxy, since demos omit the graph action ID.
		const double JumpWeight = bHasAirAge && FMath::IsFinite(State.VerticalVelocity)
			? FMath::SmoothStep(0.0, 145.0, static_cast<double>(State.VerticalVelocity))
				* (1.0 - FMath::SmoothStep(0.10, 0.24, AirAge)) : 0.0;
		AddAirClips(Blend, *Set, State.LocalVelocity, JumpWeight, Crouch, true, AirAge);
		AddAirClips(Blend, *Set, State.LocalVelocity, 1.0 - JumpWeight, Crouch, false, AirAge * 0.5);
	}
	else
	{
		AddClip(Blend, *Set, IdleName, (1.0 - Crouch) * (1.0 - StandingMove), State.Phase, State.TimeSeconds, true);
		AddDirectionalClips(Blend, *Set, WalkClips, Direction, (1.0 - Crouch) * StandingMove * (1.0 - Running), State.Phase);
		AddDirectionalClips(Blend, *Set, RunClips, Direction, (1.0 - Crouch) * StandingMove * Running, State.Phase);
		AddClip(Blend, *Set, CrouchIdleName, Crouch * (1.0 - CrouchMove), State.Phase, State.TimeSeconds, true);
		AddDirectionalClips(Blend, *Set, CrouchClips, Direction, Crouch * CrouchMove, State.Phase);
		AddTurnClips(TurnBlend, *Set, State, Speed, Crouch);
		if (FMath::IsFinite(State.LandAge) && State.LandAge >= 0.0 && State.LandAge < 0.75)
		{
			const double LandWeight = FMath::SmoothStep(0.0, 0.04, State.LandAge);
			AddDrawClip(LandBlend, *Set, LandName, (1.0 - Crouch) * LandWeight, State.LandAge);
			AddDrawClip(LandBlend, *Set, CrouchLandName, Crouch * LandWeight, State.LandAge);
		}
	}
	if (Blend.IsEmpty())
	{
		return false;
	}

	FBlend DrawBlend;
	if (FMath::IsFinite(State.DrawAge) && State.DrawAge >= 0.0)
	{
		FName DrawKey = State.DrawWeaponSet;
		if (DrawKey.IsNone())
		{
			DrawKey = State.WeaponSet == KnifeName ? KnifeName
				: State.WeaponSet == PistolName ? FName(TEXT("glock")) : FName(TEXT("ak47"));
		}
		if (FClipSet* Draw = Cache.FindDraw(DrawKey))
		{
			AddDrawClip(DrawBlend, *Draw, DrawStandingName, 1.0 - Crouch, State.DrawAge);
			AddDrawClip(DrawBlend, *Draw, DrawCrouchedName, Crouch, State.DrawAge);
		}
	}

	FBlend ThrowBlend;
	if (FMath::IsFinite(State.ThrowAge) && State.ThrowAge >= -CrouchedThrowRelease)
	{
		if (FClipSet* Throw = Cache.FindDraw(State.ThrowWeaponSet))
		{
			AddThrowClips(ThrowBlend, *Throw, Crouch, State.ThrowAge, State.ThrowWeaponSet == FName(TEXT("c4")));
		}
	}

	const TArray<FTransform>& Reference = Skeleton.GetRefBonePose();
	const FTransform RootInverse(Reference[RootIndex].GetRotation().Inverse());
	OutLocal = Reference;
	for (int32 BoneIndex = 0; BoneIndex < Reference.Num(); ++BoneIndex)
	{
		const int32 ParentIndex = Skeleton.GetParentIndex(BoneIndex);
		if (BoneIndex == RootIndex || ParentIndex == INDEX_NONE)
		{
			continue;
		}
		const FName BoneName = Skeleton.GetBoneName(BoneIndex);
		const FName ParentName = Skeleton.GetBoneName(ParentIndex);
		const bool bWeaponSocket = BoneName == WeaponName || BoneName == WeaponPivotName;
		const bool bRootChild = ParentIndex == RootIndex;
		FTransform& Output = OutLocal[BoneIndex];
		BlendTracks(Blend, BoneName, ParentName, Reference[BoneIndex], RootInverse, bRootChild, bWeaponSocket, Output);
		if (!TurnBlend.IsEmpty())
		{
			FTransform TurnPose = Output;
			const float Weight = BlendTracks(TurnBlend, BoneName, ParentName, Reference[BoneIndex],
				RootInverse, bRootChild, bWeaponSocket, TurnPose);
			Output.BlendWith(TurnPose, FMath::Min(1.0f, Weight));
		}
		if (!DrawBlend.IsEmpty() && IsUpperBody(Skeleton, BoneIndex))
		{
			FTransform DrawPose = Output;
			const float Weight = BlendTracks(DrawBlend, BoneName, ParentName, Reference[BoneIndex],
				RootInverse, bRootChild, bWeaponSocket, DrawPose);
			const float DrawWeight = FMath::Min(1.0f, Weight);
			Output.BlendWith(DrawPose, DrawWeight);
			static const FName LeftHandName(TEXT("hand_L"));
			if (OutLeftDrawWeight && BoneName == LeftHandName)
			{
				*OutLeftDrawWeight = DrawWeight;
			}
		}
		if (!LandBlend.IsEmpty())
		{
			ApplyLanding(LandBlend, BoneName, ParentName, RootInverse, bRootChild, Output);
		}
		if (!ThrowBlend.IsEmpty() && IsUpperBody(Skeleton, BoneIndex))
		{
			FTransform ThrowPose = Output;
			const float Weight = FMath::Min(1.0f, BlendTracks(ThrowBlend, BoneName, ParentName,
				Reference[BoneIndex], RootInverse, bRootChild, bWeaponSocket, ThrowPose));
			Output.BlendWith(ThrowPose, Weight);
			if (OutThrowWeight && !bWeaponSocket)
			{
				*OutThrowWeight = FMath::Max(*OutThrowWeight, Weight);
			}
		}
	}
	return true;
}
}

#if WITH_EDITOR && WITH_DEV_AUTOMATION_TESTS
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FC2UNativeLocomotionGenerateTest, "C2U.Native.Locomotion.Generate",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FC2UNativeLocomotionGenerateTest::RunTest(const FString& Parameters)
{
	const FString Source = FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_NATIVE_LOCOMOTION_SOURCE"));
	const FString Output = FPlatformMisc::GetEnvironmentVariable(TEXT("C2U_NATIVE_LOCOMOTION_OUTPUT"));
	FString Error;
	int32 ClipCount = 0;
	if (!C2U::BakeNativeLocomotion(Source, Output, Error, &ClipCount))
	{
		AddError(Error);
		return false;
	}
	const FString Path = Output.IsEmpty() ? C2U::GetNativeLocomotionCachePath()
		: FPaths::ConvertRelativePathToFull(Output);
	C2U::FClipGroups Sets;
	C2U::FClipGroups Draws;
	if (!TestTrue(TEXT("Load the baked locomotion archive without source files"),
		C2U::ReadNativeCache(Path, nullptr, Sets, Draws)))
	{
		return false;
	}
	int32 ReadCount = 0;
	for (const C2U::FClipGroups* Groups : {&Sets, &Draws})
	{
		for (const auto& Group : *Groups)
		{
			ReadCount += Group.Value.Num();
		}
	}
	if (!TestEqual(TEXT("Native locomotion clip slot count"), ReadCount, ClipCount))
	{
		return false;
	}

	const FString Directory = Source.IsEmpty() ? C2U::GetLocomotionSourceDirectory()
		: FPaths::ConvertRelativePathToFull(Source);
	const FString ManifestPath = FPaths::Combine(Directory, TEXT("manifest.json"));
	TArray<uint8> Bytes;
	C2U::FClipGroups SourceSets;
	C2U::FClipGroups SourceDraws;
	if (!C2U::ReadManifestBytes(ManifestPath, Bytes) || !C2U::ParseManifest(Bytes, Directory, SourceSets, SourceDraws))
	{
		AddError(TEXT("Unable to reopen the source manifest for transform comparison: ") + ManifestPath);
		return false;
	}

	const auto SameTransform = [](const FTransform& Left, const FTransform& Right)
	{
		return Left.GetRotation() == Right.GetRotation() && Left.GetTranslation() == Right.GetTranslation()
			&& Left.GetScale3D() == Right.GetScale3D();
	};
	const auto CheckClip = [&](C2U::FClipSet& SourceSet, C2U::FClipSet& NativeSet, FName Key)
	{
		const C2U::FClip* SourceClip = C2U::FindClip(SourceSet, Key);
		const C2U::FClip* NativeClip = C2U::FindClip(NativeSet, Key);
		if (!SourceClip || !NativeClip || SourceClip->Duration != NativeClip->Duration
			|| SourceClip->FrameCount != NativeClip->FrameCount || SourceClip->Tracks.Num() != NativeClip->Tracks.Num())
		{
			return false;
		}
		for (const auto& Bone : SourceClip->Tracks)
		{
			const C2U::FClipTrack* Track = NativeClip->Tracks.Find(Bone.Key);
			if (!Track || Track->ParentName != Bone.Value.ParentName || !SameTransform(Track->Rest, Bone.Value.Rest))
			{
				return false;
			}
			for (int32 Frame = 0; Frame < SourceClip->FrameCount; ++Frame)
			{
				if (!SameTransform(Track->Frames[Frame], Bone.Value.Frames[Frame]))
				{
					return false;
				}
			}
		}
		return true;
	};
	C2U::FClipSet& SourceRifle = SourceSets.FindChecked(C2U::RifleName);
	C2U::FClipSet* NativeRifle = Sets.Find(C2U::RifleName);
	if (!TestNotNull(TEXT("Native rifle clips"), NativeRifle))
	{
		return false;
	}
	for (FName Key : {C2U::IdleName, C2U::LandName, C2U::CrouchLandName})
	{
		if (SourceRifle.Contains(Key) && !TestTrue(TEXT("Exact rest and sampled transforms for ") + Key.ToString(),
			CheckClip(SourceRifle, *NativeRifle, Key)))
		{
			return false;
		}
	}
	AddInfo(FString::Printf(TEXT("Baked %d native locomotion clip slots to %s"), ClipCount, *Path));
	return true;
}
#endif
