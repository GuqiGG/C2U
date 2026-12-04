#include "C2UMapBreakables.h"

#include "C2UMapActor.h"
#include "C2USceneData.h"
#include "Algo/BinarySearch.h"
#include "Components/StaticMeshComponent.h"
#include "Dom/JsonObject.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "StaticMeshResources.h"
#include "glTFRuntimeAsset.h"

DEFINE_LOG_CATEGORY_STATIC(LogC2UBreakables, Log, All);

namespace C2U
{
namespace
{
const FName IntactTag(TEXT("C2U.Breakable.Intact"));
const FName FragmentTag(TEXT("C2U.Breakable.Fragment"));
const FName RevealTag(TEXT("C2U.Breakable.Reveal"));
constexpr int32 MaxProps = 128;
constexpr int32 MaxFragments = 128;
constexpr int32 MaxPerProp = 20;
constexpr int32 MaxSourceTriangles = 8192;
constexpr double MotionHz = 60.0;
constexpr int32 MotionFrames = 121;

bool JsonVec(const FJsonObject& Object, const TCHAR* Key, FVector& Out)
{
	const TArray<TSharedPtr<FJsonValue>>* Array = nullptr;
	if (!Object.TryGetArrayField(Key, Array) || Array->Num() != 3)
	{
		return false;
	}
	for (int32 Axis = 0; Axis < 3; ++Axis)
	{
		if (!(*Array)[Axis]->TryGetNumber(Out[Axis]) || !FMath::IsFinite(Out[Axis]))
		{
			return false;
		}
	}
	return true;
}

TArray<int32> JsonNodes(const FJsonObject& Object, const TCHAR* Key)
{
	TArray<int32> Result;
	const TArray<TSharedPtr<FJsonValue>>* Array = nullptr;
	if (Object.TryGetArrayField(Key, Array))
	{
		for (const TSharedPtr<FJsonValue>& Value : *Array)
		{
			double Number;
			if (Value->TryGetNumber(Number) && Number >= 0 && Number <= MAX_int32 && FMath::FloorToInt64(Number) == Number)
			{
				Result.AddUnique(static_cast<int32>(Number));
			}
		}
	}
	return Result;
}

FVector ToVector(const FVec3f& V)
{
	return FVector(V.X, V.Y, V.Z);
}

int32 ThinAxis(const FVector& Size)
{
	return Size.X <= Size.Y && Size.X <= Size.Z ? 0 : (Size.Y <= Size.Z ? 1 : 2);
}

bool IsBreakEvent(const FEvent& Event)
{
	return Event.Name == "break_prop" || Event.Name == "break_breakable" || Event.Name == "broken_breakable"
		|| Event.Name == "door_break" || Event.Name == "prop_break" || Event.Name == "breakable_break";
}
} // namespace

void FMapBreakables::LoadBindings(const FString& GltfPath, UglTFRuntimeAsset& Asset)
{
	const FString Sidecar = FPaths::ChangeExtension(GltfPath, TEXT("")) + TEXT("_breakables.json");
	FString Text;
	if (FFileHelper::LoadFileToString(Text, *Sidecar))
	{
		TSharedPtr<FJsonObject> Root;
		const TArray<TSharedPtr<FJsonValue>>* Entries = nullptr;
		double Version = 0;
		if (!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Root) || !Root
			|| !Root->TryGetNumberField(TEXT("version"), Version) || Version != 1
			|| !Root->TryGetArrayField(TEXT("breakables"), Entries))
		{
			UE_LOG(LogC2UBreakables, Warning, TEXT("Invalid breakables manifest: %s"), *Sidecar);
			return;
		}
		for (int32 Node : JsonNodes(*Root, TEXT("hidden_nodes")))
		{
			HiddenNodes.Add(Node);
		}
		for (const TSharedPtr<FJsonValue>& Entry : *Entries)
		{
			const TSharedPtr<FJsonObject>* Object = nullptr;
			if (!Entry->TryGetObject(Object) || !Object || !*Object || Props.Num() >= MaxProps)
			{
				continue;
			}
			FProp Prop;
			if (!(*Object)->TryGetStringField(TEXT("id"), Prop.Id) || Prop.Id.IsEmpty())
			{
				continue;
			}
			(*Object)->TryGetStringField(TEXT("kind"), Prop.Kind);
			(*Object)->TryGetNumberField(TEXT("source_id"), Prop.SourceId);
			(*Object)->TryGetNumberField(TEXT("entity_id"), Prop.EntityId);
			(*Object)->TryGetStringField(TEXT("model"), Prop.Model);
			FVector Origin;
			if (JsonVec(**Object, TEXT("position"), Origin))
			{
				Prop.MapOrigin = Origin;
			}
			const TArray<int32> FragmentNodes = JsonNodes(**Object, TEXT("fragment_nodes"));
			const TArray<int32> IntactNodes = JsonNodes(**Object, TEXT("nodes"));
			if (IntactNodes.IsEmpty() || IntactNodes.Num() > MaxPerProp)
			{
				continue;
			}
			for (int32 Node : IntactNodes)
			{
				FSource& Source = Prop.Sources.AddDefaulted_GetRef();
				Source.Node = Node;
				Source.bFragment = !(*Object)->HasField(TEXT("fragment_nodes")) || FragmentNodes.Contains(Node);
			}
			for (int32 Node : JsonNodes(**Object, TEXT("reveal_nodes")))
			{
				if (!IntactNodes.Contains(Node) && Prop.Sources.Num() < 2 * MaxPerProp)
				{
					FSource& Source = Prop.Sources.AddDefaulted_GetRef();
					Source.Node = Node;
					Source.bReveal = true;
					Source.bFragment = false;
				}
			}
			Props.Add(MoveTemp(Prop));
		}
	}
	RegisterBindings(Asset);
}

void FMapBreakables::RegisterBindings(UglTFRuntimeAsset& Asset)
{
	for (int32 Index = 0; Index < Props.Num(); ++Index)
	{
		FProp& Prop = Props[Index];
		bool bValid = false;
		for (FSource& Source : Prop.Sources)
		{
			FglTFRuntimeNode Node;
			if (HiddenNodes.Contains(Source.Node) || NodeBindings.Contains(Source.Node) || !Asset.GetNode(Source.Node, Node) || Node.MeshIndex < 0)
			{
				Prop.bDisabled = true;
				break;
			}
			bValid |= !Source.bReveal && Source.bFragment;
		}
		if (!bValid || Prop.bDisabled)
		{
			Prop.bDisabled = true;
			continue;
		}
		for (int32 Part = 0; Part < Prop.Sources.Num(); ++Part)
		{
			const FSource& Source = Prop.Sources[Part];
			NodeBindings.Add(Source.Node, TPair<int32, int32>(Index, Part));
			if (Source.bFragment)
			{
				FglTFRuntimeNode Node;
				Asset.GetNode(Source.Node, Node);
				MeshIndices.Add(Node.MeshIndex);
			}
		}
	}
}

void FMapBreakables::BindNode(int32 NodeIndex, UStaticMeshComponent& Component)
{
	if (HiddenNodes.Contains(NodeIndex))
	{
		Component.SetVisibility(false);
		Component.SetCollisionEnabled(ECollisionEnabled::NoCollision);
		return;
	}
	if (const TPair<int32, int32>* Binding = NodeBindings.Find(NodeIndex))
	{
		FSource& Source = Props[Binding->Key].Sources[Binding->Value];
		Source.Component = &Component;
		Source.Collision = Component.GetCollisionEnabled();
		Source.bVisible = Component.IsVisible();
		Component.ComponentTags.AddUnique(Source.bReveal ? RevealTag : IntactTag);
		if (Source.bReveal)
		{
			Component.SetVisibility(false);
			Component.SetCollisionEnabled(ECollisionEnabled::NoCollision);
		}
	}
}

void FMapBreakables::BuildBounds(FProp& Prop, const FTransform& MapTransform)
{
	Prop.Bounds = FBox(ForceInit);
	for (const FSource& Source : Prop.Sources)
	{
		const UStaticMeshComponent* Component = Source.Component.Get();
		if (!Component || !Component->GetStaticMesh())
		{
			Prop.bDisabled = true;
			return;
		}
		if (Source.bFragment)
		{
			Prop.Bounds += Component->GetStaticMesh()->GetBoundingBox().TransformBy(Component->GetComponentTransform());
		}
	}
	Prop.bDisabled = !Prop.Bounds.IsValid;
	if (Prop.MapOrigin)
	{
		Prop.WorldOrigin = MapTransform.TransformPosition(*Prop.MapOrigin);
	}
}

void FMapBreakables::Initialize(AC2UMapActor& Owner, UglTFRuntimeAsset& Asset, const FScene& Scene)
{
	MapOwner = &Owner;
	LastRound = INDEX_NONE;
	LastTick = -TNumericLimits<double>::Max();
	TickRate = FMath::IsFinite(Scene.Meta.TickRate) && Scene.Meta.TickRate > 0 ? Scene.Meta.TickRate : 64.0;
	RoundStarts.Reset();
	RoundStarts.Add(Scene.Meta.FirstTick);
	for (const FEvent& Event : Scene.Events)
	{
		if (Event.Name == "round_start" && Event.Tick > RoundStarts.Last() && Event.Tick <= Scene.Meta.LastTick)
		{
			RoundStarts.Add(Event.Tick);
		}
	}
	const FTransform World = Owner.GetActorTransform();
	for (FProp& Prop : Props)
	{
		SetBroken(Prop, false);
		Prop.BakedRound = INDEX_NONE;
		Prop.Breaks.Reset();
		Prop.Breaks.SetNum(RoundStarts.Num());
		if (!Prop.bDisabled)
		{
			BuildBounds(Prop, World);
		}
	}
	for (const FEvent& Event : Scene.Events)
	{
		if (!IsBreakEvent(Event) || Event.Tick < Scene.Meta.FirstTick || Event.Tick > Scene.Meta.LastTick)
		{
			continue;
		}
		const FValue* Position = Event.Find("position");
		const bool bHasPos = Position && Position->Kind == FValue::EKind::Vec3 && !ToVector(Position->Vec3).ContainsNaN();
		const FVector Point = bHasPos ? World.TransformPosition(ToVector(Position->Vec3)) : FVector::ZeroVector;
		const FValue* Evidence = Event.Find("evidence");
		const bool bEntityRemoval = Evidence && Evidence->Kind == FValue::EKind::Str && Evidence->Str == "entity_removed";
		const FValue* Id = Event.Find("breakable_id");
		if (!Id)
		{
			Id = Event.Find("hammer_id");
		}
		const FValue* SourceId = Event.Find("source_id");
		const FValue* EntityId = Event.Find("entindex");
		const FValue* Model = Event.Find("model");
		// The older converter emits this marker only for the audited market shutter
		// delete + authored replacement. It has no model field in existing scenes.
		const bool bLegacyShutter = bEntityRemoval && !Id && !SourceId && !Model;
		int32 Best = INDEX_NONE;
		bool bAmbiguous = false;
		for (int32 I = 0; I < Props.Num(); ++I)
		{
			const FProp& Prop = Props[I];
			if (Prop.bDisabled
				|| (Id && (Id->Kind != FValue::EKind::Str || Prop.Id != UTF8_TO_TCHAR(Id->Str.c_str())))
				|| (SourceId && (SourceId->Kind != FValue::EKind::Int || Prop.SourceId < 0 || Prop.SourceId != SourceId->Int))
				|| (Model && (Model->Kind != FValue::EKind::Str || Prop.Model != UTF8_TO_TCHAR(Model->Str.c_str()))))
			{
				continue;
			}
			if (bEntityRemoval)
			{
				if ((bLegacyShutter && (Scene.Meta.MapName != "de_mirage" || Prop.Model != TEXT("models/props/de_mirage/shutter_window_l_breakable.vmdl")))
					|| !bHasPos || !Prop.MapOrigin || FVector::DistSquared(Prop.WorldOrigin, Point) > FMath::Square(4.5))
				{
					continue;
				}
			}
			else
			{
				// A network index is useful only with an explicit binding. A mismatched
				// identity must never retarget an adjacent prop by proximity.
				if ((EntityId && (EntityId->Kind != FValue::EKind::Int || Prop.EntityId < 0 || Prop.EntityId != EntityId->Int))
					|| (bHasPos && Prop.Bounds.ComputeSquaredDistanceToPoint(Point) > FMath::Square(4.5))
					|| (!Id && !SourceId && !EntityId && !bHasPos))
				{
					continue;
				}
			}
			if (Best != INDEX_NONE)
			{
				bAmbiguous = true;
				break;
			}
			Best = I;
		}
		if (Best != INDEX_NONE && !bAmbiguous)
		{
			FProp& Prop = Props[Best];
			const int32 Round = Algo::UpperBound(RoundStarts, Event.Tick) - 1;
			if (!Prop.Breaks[Round])
			{
				const FVector Impact = bHasPos && !bEntityRemoval ? Point : Prop.Bounds.GetCenter();
				Prop.Breaks[Round] = FBreak{static_cast<double>(Event.Tick), Impact, FVector::ZeroVector};
			}
		}
	}
	int32 Remaining = MaxFragments;
	for (FProp& Prop : Props)
	{
		if (Prop.bDisabled)
		{
			continue;
		}
		int32 Events = 0;
		for (const TOptional<FBreak>& Break : Prop.Breaks)
		{
			Events += Break.IsSet() ? 1 : 0;
		}
		if (Events > 0 && (Prop.Fragments.Num() > 0 || BuildFragments(Owner, Asset, Prop, FMath::Min(Remaining, MaxPerProp))))
		{
			Remaining -= Prop.Fragments.Num();
			double First = TNumericLimits<double>::Max();
			for (const TOptional<FBreak>& Break : Prop.Breaks)
			{
				if (Break)
				{
					First = FMath::Min(First, Break->Tick);
				}
			}
			UE_LOG(LogC2UBreakables, Log, TEXT("%s: %d break(s), first tick %.3f, %d fragments"), *Prop.Id, Events, First, Prop.Fragments.Num());
		}
	}
	Sample(Scene.Meta.FirstTick);
}

namespace
{
struct FChipVertex
{
	FVector P = FVector::ZeroVector;
	FVector N = FVector::ZeroVector;
	FVector T = FVector::ZeroVector;
	FVector2D UV[MAX_STATIC_TEXCOORDS];
	FLinearColor Color = FLinearColor::White;
	double Sign = 1.0;

	FChipVertex()
	{
		for (FVector2D& Coordinate : UV)
		{
			Coordinate = FVector2D::ZeroVector;
		}
	}
};

struct FChipTriangle
{
	FChipVertex V[3];
	int32 Slot = 0;
};

using FChip = TArray<FChipTriangle>;
constexpr double CutEpsilon = 0.005;

FBox ChipBounds(const FChip& Chip)
{
	FBox Box(ForceInit);
	for (const FChipTriangle& Triangle : Chip)
	{
		for (const FChipVertex& Vertex : Triangle.V)
		{
			Box += Vertex.P;
		}
	}
	return Box;
}

FChipVertex CutVertex(const FChipVertex& A, const FChipVertex& B, double Alpha)
{
	FChipVertex Out;
	Out.P = FMath::Lerp(A.P, B.P, Alpha);
	Out.N = FMath::Lerp(A.N, B.N, Alpha).GetSafeNormal();
	Out.T = FMath::Lerp(A.T, B.T, Alpha).GetSafeNormal();
	Out.Color = FMath::Lerp(A.Color, B.Color, static_cast<float>(Alpha));
	Out.Sign = Alpha < 0.5 ? A.Sign : B.Sign;
	for (int32 Channel = 0; Channel < MAX_STATIC_TEXCOORDS; ++Channel)
	{
		Out.UV[Channel] = FMath::Lerp(A.UV[Channel], B.UV[Channel], Alpha);
	}
	return Out;
}

// Slice the actual textured shell. For each closed intersection contour, its shared
// outline stays on the cut plane, while the interior is torn into matching ridges.
// Open contours in decorative, single-sided trim are left open.
void SplitChip(const FChip& Chip, const FVector& Point, const FVector& Normal, double Ridge, FChip (&Out)[2])
{
	struct FEdge { FChipVertex A; FChipVertex B; int32 Slot; };
	TArray<FEdge> Edges;
	for (const FChipTriangle& Tri : Chip)
	{
		double D[3];
		for (int32 I = 0; I < 3; ++I)
		{
			D[I] = FVector::DotProduct(Tri.V[I].P - Point, Normal);
		}
		if (D[0] >= 0 && D[1] >= 0 && D[2] >= 0)
		{
			Out[1].Add(Tri);
			continue;
		}
		if (D[0] <= 0 && D[1] <= 0 && D[2] <= 0)
		{
			Out[0].Add(Tri);
			continue;
		}
		TArray<FChipVertex, TInlineAllocator<4>> Polygon[2];
		TArray<FChipVertex, TInlineAllocator<2>> Hits;
		for (int32 I = 0; I < 3; ++I)
		{
			const int32 J = (I + 1) % 3;
			const int32 Side = D[I] >= 0 ? 1 : 0;
			Polygon[Side].Add(Tri.V[I]);
			if ((D[I] >= 0) != (D[J] >= 0))
			{
				const FChipVertex Hit = CutVertex(Tri.V[I], Tri.V[J], D[I] / (D[I] - D[J]));
				Polygon[0].Add(Hit);
				Polygon[1].Add(Hit);
				Hits.Add(Hit);
			}
		}
		for (int32 Side = 0; Side < 2; ++Side)
		{
			for (int32 I = 1; I + 1 < Polygon[Side].Num(); ++I)
			{
				Out[Side].Add(FChipTriangle{{Polygon[Side][0], Polygon[Side][I], Polygon[Side][I + 1]}, Tri.Slot});
			}
		}
		if (Hits.Num() == 2 && !Hits[0].P.Equals(Hits[1].P, CutEpsilon))
		{
			Edges.Add(FEdge{Hits[0], Hits[1], Tri.Slot});
		}
	}
	while (!Edges.IsEmpty())
	{
		const FEdge Start = Edges.Pop(EAllowShrinking::No);
		TArray<FChipVertex> Loop{Start.A, Start.B};
		bool bClosed = false;
		while (Loop.Num() <= 512)
		{
			int32 Found = INDEX_NONE;
			bool bReverse = false;
			for (int32 I = 0; I < Edges.Num(); ++I)
			{
				if (Edges[I].A.P.Equals(Loop.Last().P, CutEpsilon) || Edges[I].B.P.Equals(Loop.Last().P, CutEpsilon))
				{
					Found = I;
					bReverse = Edges[I].B.P.Equals(Loop.Last().P, CutEpsilon);
					break;
				}
			}
			if (Found == INDEX_NONE)
			{
				break;
			}
			const FChipVertex Next = bReverse ? Edges[Found].A : Edges[Found].B;
			Edges.RemoveAtSwap(Found, EAllowShrinking::No);
			if (Next.P.Equals(Loop[0].P, CutEpsilon))
			{
				bClosed = true;
				break;
			}
			Loop.Add(Next);
		}
		if (!bClosed || Loop.Num() < 3)
		{
			continue;
		}
		FChipVertex Center = Loop[0];
		for (int32 I = 1; I < Loop.Num(); ++I)
		{
			Center = CutVertex(Center, Loop[I], 1.0 / (I + 1));
		}
		FVector EdgeAxis = FVector::ZeroVector;
		for (const FChipVertex& V : Loop)
		{
			if (FVector::DistSquared(V.P, Center.P) > EdgeAxis.SizeSquared())
			{
				EdgeAxis = V.P - Center.P;
			}
		}
		const double Depth = FMath::Min(Ridge, EdgeAxis.Size() * 0.24);
		TArray<FChipVertex> Inner;
		Inner.Reserve(Loop.Num());
		for (int32 I = 0; I < Loop.Num(); ++I)
		{
			FChipVertex V = CutVertex(Loop[I], Center, 0.53);
			V.P += Normal * (Depth * ((I % 3) - 1) * 0.64);
			Inner.Add(V);
		}
		Center.P += Normal * Depth;
		const auto AddFace = [&](FChipVertex A, FChipVertex B, FChipVertex C)
		{
			FChipTriangle Face{{A, B, C}, Start.Slot};
			FVector N = FVector::CrossProduct(C.P - A.P, B.P - A.P).GetSafeNormal();
			if (N.IsNearlyZero())
			{
				return;
			}
			if (FVector::DotProduct(N, Normal) < 0.0)
			{
				Swap(Face.V[0], Face.V[1]);
				N = -N;
			}
			const FVector T = (Face.V[1].P - Face.V[0].P).GetSafeNormal();
			for (FChipVertex& V : Face.V)
			{
				V.N = N;
				V.T = T;
			}
			Out[0].Add(Face);
			Swap(Face.V[0], Face.V[1]);
			for (FChipVertex& V : Face.V)
			{
				V.N = -N;
			}
			Out[1].Add(Face);
		};
		for (int32 I = 0; I < Loop.Num(); ++I)
		{
			const int32 J = (I + 1) % Loop.Num();
			AddFace(Loop[I], Loop[J], Inner[J]);
			AddFace(Loop[I], Inner[J], Inner[I]);
			AddFace(Inner[I], Inner[J], Center);
		}
	}
}

bool ReadChip(const UStaticMeshComponent& Component, FChip& Triangles, int32& UVCount, bool& bHasColors)
{
	const UStaticMesh* Mesh = Component.GetStaticMesh();
	const FStaticMeshRenderData* RenderData = Mesh ? Mesh->GetRenderData() : nullptr;
	if (!RenderData || !Mesh->bAllowCPUAccess || RenderData->LODResources.IsEmpty())
	{
		return false;
	}
	const FStaticMeshLODResources& LOD = RenderData->LODResources[0];
	const FIndexArrayView Indices = LOD.IndexBuffer.GetArrayView();
	if (Indices.Num() < 3 || Indices.Num() > 3 * MaxSourceTriangles)
	{
		return false;
	}
	const auto& Positions = LOD.VertexBuffers.PositionVertexBuffer;
	const auto& Vertices = LOD.VertexBuffers.StaticMeshVertexBuffer;
	const auto& Colors = LOD.VertexBuffers.ColorVertexBuffer;
	UVCount = FMath::Min(static_cast<int32>(Vertices.GetNumTexCoords()), static_cast<int32>(MAX_STATIC_TEXCOORDS));
	bHasColors = LOD.bHasColorVertexData && Colors.GetNumVertices() == Positions.GetNumVertices();
	const FTransform Transform = Component.GetComponentTransform();
	const FVector Scale = Transform.GetScale3D();
	const FVector Reciprocal = FTransform::GetSafeScaleReciprocal(Scale);
	const bool bFlip = Scale.X * Scale.Y * Scale.Z < 0;
	// Work in world axes relative to the component origin. This also handles mirror
	// and non-uniform scale without changing UVs or translating the float mesh far away.
	for (const FStaticMeshSection& Section : LOD.Sections)
	{
		for (uint32 I = 0; I < Section.NumTriangles; ++I)
		{
			FChipTriangle Triangle;
			Triangle.Slot = Section.MaterialIndex;
			for (int32 Corner = 0; Corner < 3; ++Corner)
			{
				const uint32 Index = Indices[Section.FirstIndex + 3 * I + (bFlip && Corner > 0 ? 3 - Corner : Corner)];
				if (Index >= Positions.GetNumVertices())
				{
					return false;
				}
				FChipVertex& V = Triangle.V[Corner];
				V.P = Transform.TransformVector(FVector(Positions.VertexPosition(Index)));
				const FVector4f Normal = Vertices.VertexTangentZ(Index);
				const FVector4f Tangent = Vertices.VertexTangentX(Index);
				V.N = Transform.TransformVectorNoScale(FVector(Normal.X, Normal.Y, Normal.Z) * Reciprocal).GetSafeNormal();
				V.T = Transform.TransformVector(FVector(Tangent.X, Tangent.Y, Tangent.Z)).GetSafeNormal();
				const FVector Bitangent = Transform.TransformVector(FVector(Vertices.VertexTangentY(Index)));
				V.Sign = FVector::DotProduct(FVector::CrossProduct(V.N, V.T), Bitangent) < 0.0 ? -1.0 : 1.0;
				for (int32 Channel = 0; Channel < UVCount; ++Channel)
				{
					V.UV[Channel] = FVector2D(Vertices.GetVertexUV(Index, Channel));
				}
				if (bHasColors)
				{
					V.Color = FLinearColor::FromSRGBColor(Colors.VertexColor(Index));
				}
			}
			if (FVector::CrossProduct(Triangle.V[1].P - Triangle.V[0].P, Triangle.V[2].P - Triangle.V[0].P).SizeSquared() > 1.e-8)
			{
				Triangles.Add(Triangle);
			}
		}
	}
	return !Triangles.IsEmpty();
}
} // namespace

bool FMapBreakables::BuildFragments(AC2UMapActor& Owner, UglTFRuntimeAsset& Asset, FProp& Prop, int32 Limit)
{
	int32 PartsLeft = 0;
	for (const FSource& Source : Prop.Sources)
	{
		PartsLeft += Source.bFragment ? 1 : 0;
	}
	if (PartsLeft == 0 || Limit < PartsLeft)
	{
		return false;
	}
	const bool bWood = Prop.Kind.Equals(TEXT("wood"), ESearchCase::IgnoreCase);
	const bool bGlass = Prop.Kind.Equals(TEXT("glass"), ESearchCase::IgnoreCase);
	FRandomStream Random(FCrc::StrCrc32(*Prop.Id));
	for (const FSource& Source : Prop.Sources)
	{
		UStaticMeshComponent* Original = Source.Component.Get();
		if (!Source.bFragment || !Original)
		{
			continue;
		}
		--PartsLeft;
		TArray<FChip> Chips;
		int32 UVCount = 0;
		bool bHasColors = false;
		if (!ReadChip(*Original, Chips.AddDefaulted_GetRef(), UVCount, bHasColors))
		{
			PartsLeft = MAX_int32;
			break;
		}
		const FTransform World = Original->GetComponentTransform();
		const FVector LocalSize = Original->GetStaticMesh()->GetBoundingBox().GetSize() * World.GetScale3D().GetAbs();
		const int32 SheetAxis = ThinAxis(LocalSize);
		FVector Axis[3] = {World.GetUnitAxis(EAxis::X), World.GetUnitAxis(EAxis::Y), World.GetUnitAxis(EAxis::Z)};
		const FVector Sheet = Axis[SheetAxis];
		const int32 PerPart = FMath::Min(bWood ? 12 : (bGlass ? 8 : 2), Limit - Prop.Fragments.Num() - PartsLeft);
		for (int32 Cut = 0; Cut + 1 < PerPart; ++Cut)
		{
			int32 Largest = INDEX_NONE;
			double LargestSpan = 0.0;
			int32 MainAxis = INDEX_NONE;
			double Min = 0.0;
			double Max = 0.0;
			for (int32 C = 0; C < Chips.Num(); ++C)
			{
				for (int32 A = 0; A < 3; ++A)
				{
					if (A == SheetAxis)
					{
						continue;
					}
					double Lo = TNumericLimits<double>::Max();
					double Hi = -Lo;
					for (const FChipTriangle& Tri : Chips[C])
					{
						for (const FChipVertex& V : Tri.V)
						{
							const double D = FVector::DotProduct(V.P, Axis[A]);
							Lo = FMath::Min(Lo, D);
							Hi = FMath::Max(Hi, D);
						}
					}
					if (Hi - Lo > LargestSpan)
					{
						Largest = C;
						MainAxis = A;
						LargestSpan = Hi - Lo;
						Min = Lo;
						Max = Hi;
					}
				}
			}
			if (Largest == INDEX_NONE || LargestSpan < 10.0)
			{
				break;
			}
			const FBox Box = ChipBounds(Chips[Largest]);
			const FVector A = Axis[MainAxis];
			const FVector Other = FVector::CrossProduct(Sheet, A).GetSafeNormal();
			const FVector Normal = (A + Other * Random.FRandRange(-0.70f, 0.70f) + Sheet * Random.FRandRange(-0.5f, 0.5f)).GetSafeNormal();
			const FVector Center = Box.GetCenter();
			const FVector Point = Center + A * (FMath::Lerp(Min, Max, static_cast<double>(Random.FRandRange(0.32f, 0.68f))) - FVector::DotProduct(Center, A));
			FChip Sides[2];
			SplitChip(Chips[Largest], Point, Normal, bWood ? Random.FRandRange(2.5f, 8.0f) : 1.0, Sides);
			if (Sides[0].Num() < 4 || Sides[1].Num() < 4 || Sides[0].Num() + Sides[1].Num() > 2 * MaxSourceTriangles)
			{
				continue;
			}
			Chips[Largest] = MoveTemp(Sides[0]);
			Chips.Add(MoveTemp(Sides[1]));
		}
		for (const FChip& Chip : Chips)
		{
			const FBox Box = ChipBounds(Chip);
			const FVector Pivot = Box.GetCenter();
			TArray<FglTFRuntimeMeshLOD> LODs;
			FglTFRuntimeMeshLOD& LOD = LODs.AddDefaulted_GetRef();
			TMap<int32, int32> Slots;
			for (const FChipTriangle& Tri : Chip)
			{
				const int32* Existing = Slots.Find(Tri.Slot);
				const int32 Slot = Existing ? *Existing : LOD.Primitives.AddDefaulted();
				FglTFRuntimePrimitive& Primitive = LOD.Primitives[Slot];
				if (!Existing)
				{
					Slots.Add(Tri.Slot, Slot);
					Primitive.bHasMaterial = true;
					Primitive.Material = Original->GetMaterial(Tri.Slot);
					Primitive.UVs.SetNum(UVCount);
				}
				for (const FChipVertex& V : Tri.V)
				{
					Primitive.Indices.Add(Primitive.Positions.Add(V.P - Pivot));
					Primitive.Normals.Add(V.N);
					Primitive.Tangents.Add(FVector4(V.T.X, V.T.Y, V.T.Z, V.Sign));
					for (int32 Channel = 0; Channel < UVCount; ++Channel)
					{
						Primitive.UVs[Channel].Add(V.UV[Channel]);
					}
					if (bHasColors)
					{
						Primitive.Colors.Emplace(V.Color.R, V.Color.G, V.Color.B, V.Color.A);
					}
				}
			}
			LOD.bHasNormals = LOD.bHasTangents = true;
			LOD.bHasUV = UVCount > 0;
			LOD.bHasVertexColors = bHasColors;
			FglTFRuntimeStaticMeshConfig Config;
			Config.Outer = &Owner;
			// Pieces are movable and small. Skip per-piece Lumen card and collision cooks.
			UStaticMesh* Mesh = Asset.LoadStaticMeshFromRuntimeLODs(LODs, Config);
			if (!Mesh)
			{
				PartsLeft = MAX_int32;
				break;
			}
			UStaticMeshComponent* Component = NewObject<UStaticMeshComponent>(&Owner, NAME_None, RF_Transient);
			Component->SetMobility(EComponentMobility::Movable);
			Component->SetStaticMesh(Mesh);
			Component->SetCollisionEnabled(ECollisionEnabled::NoCollision);
			Component->SetCanEverAffectNavigation(false);
			Component->ComponentTags.Add(FragmentTag);
			Component->SetVisibility(false);
			Component->SetupAttachment(Owner.GetRootComponent());
			const FVector Origin = World.GetLocation() + Pivot;
			Component->SetWorldLocation(Origin);
			Component->RegisterComponent();
			FFragment& Fragment = Prop.Fragments.AddDefaulted_GetRef();
			Fragment.Component = Component;
			Fragment.Origin = Origin;
			Fragment.SheetNormal = Sheet;
			// Keep actual extrema in 26 directions. They provide cheap contact points
			// without ever using a loose bounding-box corner as the apparent ground contact.
			for (int32 X = -1; X <= 1; ++X)
			{
				for (int32 Y = -1; Y <= 1; ++Y)
				{
					for (int32 Z = -1; Z <= 1; ++Z)
					{
						if (X == 0 && Y == 0 && Z == 0)
						{
							continue;
						}
						const FVector Direction(X, Y, Z);
						FVector Best = Chip[0].V[0].P;
						for (const FChipTriangle& Tri : Chip)
						{
							for (const FChipVertex& V : Tri.V)
							{
								if (FVector::DotProduct(V.P - Best, Direction) > 0.0)
								{
									Best = V.P;
								}
							}
						}
						Fragment.SupportPoints.AddUnique(Best - Pivot);
					}
				}
			}
		}
		if (PartsLeft == MAX_int32)
		{
			break;
		}
	}
	if (PartsLeft == 0 && !Prop.Fragments.IsEmpty())
	{
		return true;
	}
	for (FFragment& Fragment : Prop.Fragments)
	{
		if (UStaticMeshComponent* Component = Fragment.Component.Get())
		{
			Component->DestroyComponent();
		}
	}
	Prop.Fragments.Reset();
	return false;
}

void FMapBreakables::BakeMotion(AC2UMapActor& Owner, FProp& Prop, int32 Round)
{
	const FBreak& Break = *Prop.Breaks[Round];
	UWorld* World = Owner.GetWorld();
	FCollisionQueryParams Query(SCENE_QUERY_STAT(C2UBreakables), true);
	for (const FProp& Other : Props)
	{
		for (const FSource& Source : Other.Sources)
		{
			if (UStaticMeshComponent* Component = Source.Component.Get())
			{
				Query.AddIgnoredComponent(static_cast<UPrimitiveComponent*>(Component));
			}
		}
	}
	const FCollisionObjectQueryParams StaticObjects(ECC_WorldStatic);
	const auto Trace = [&](FHitResult& Hit, const FVector& A, const FVector& B)
	{
		return World && World->LineTraceSingleByObjectType(Hit, A, B, StaticObjects, Query);
	};
	const bool bMetal = Prop.Kind == TEXT("metal");
	FRandomStream Random(FCrc::StrCrc32(*Prop.Id) ^ static_cast<uint32>(RoundStarts[Round]));
	constexpr double Dt = 1.0 / MotionHz;
	for (FFragment& Fragment : Prop.Fragments)
	{
		FVector Position = Fragment.Origin;
		FVector Across(Break.Direction.X, Break.Direction.Y, 0.0);
		if (Across.IsNearlyZero())
		{
			Across = Fragment.SheetNormal * (Random.FRand() < 0.5f ? -1.0 : 1.0);
		}
		const FVector Away = (Position - Break.Point).GetClampedToMaxSize(90.0);
		FVector Velocity = Across.GetSafeNormal() * Random.FRandRange(42.f, bMetal ? 117.f : 157.f)
			+ Away * 0.8 + Random.VRand() * 32.0 + FVector(0, 0, Random.FRandRange(20.f, 95.f));
		FVector Angular = Random.VRand() * Random.FRandRange(bMetal ? 3.5f : 5.f, bMetal ? 8.f : 13.f);
		FQuat Rotation = FQuat::Identity;
		FHitResult InitialFloor;
		const double FallbackFloor = Trace(InitialFloor, Position + FVector(0, 0, 9), Position - FVector(0, 0, 500))
			&& InitialFloor.ImpactNormal.Z > 0.45 ? InitialFloor.ImpactPoint.Z : Prop.Bounds.Min.Z - 15.0;
		bool bTouched = false;
		Fragment.Poses.Reset(MotionFrames);
		Fragment.Poses.Emplace(Rotation, Position);
		for (int32 Step = 1; Step < MotionFrames; ++Step)
		{
			Velocity.Z -= 980.0 * Dt;
			FVector Next = Position + Velocity * Dt;
			const FVector Planar(Next.X, Next.Y, Position.Z);
			FHitResult Wall;
			if (!Position.Equals(Planar, 0.05) && Trace(Wall, Position, Planar) && FMath::Abs(Wall.ImpactNormal.Z) < 0.55)
			{
				Next.X = Wall.ImpactPoint.X + Wall.ImpactNormal.X * 1.5;
				Next.Y = Wall.ImpactPoint.Y + Wall.ImpactNormal.Y * 1.5;
				Velocity -= Wall.ImpactNormal * (1.35 * FVector::DotProduct(Velocity, Wall.ImpactNormal));
			}
			const double Speed = Angular.Size();
			if (Speed > 0.01)
			{
				Rotation = (FQuat(Angular / Speed, Speed * Dt) * Rotation).GetNormalized();
			}
			FHitResult Floor;
			const bool bFloorHit = Trace(Floor, FVector(Next.X, Next.Y, FMath::Max(Position.Z, Next.Z) + 15.0),
				Next - FVector(0, 0, 500)) && Floor.ImpactNormal.Z > 0.45;
			const double FloorZ = bFloorHit ? Floor.ImpactPoint.Z : FallbackFloor;
			const FVector Up = bFloorHit ? Floor.ImpactNormal : FVector::UpVector;
			const auto GetLift = [&](const FQuat& Q)
			{
				double Lift = 0.0;
				for (const FVector& Point : Fragment.SupportPoints)
				{
					Lift = FMath::Max(Lift, -FVector::DotProduct(Q.RotateVector(Point), Up) / Up.Z);
				}
				return Lift + 0.25;
			};
			if (Next.Z <= FloorZ + GetLift(Rotation) || Step == MotionFrames - 1)
			{
				Next.Z = FloorZ + GetLift(Rotation);
				Velocity.Z = -FMath::Min(Velocity.Z, 0.0) * (bTouched ? 0.10 : 0.25);
				Velocity.X *= 0.68;
				Velocity.Y *= 0.68;
				Angular *= 0.72;
				if (Velocity.Z < 22.0 || Step == MotionFrames - 1)
				{
					const FVector Facing = Rotation.RotateVector(Fragment.SheetNormal);
					const FVector Target = FVector::DotProduct(Facing, Up) < 0.0 ? -Up : Up;
					const FQuat Flat = (FQuat::FindBetweenNormals(Facing, Target) * Rotation).GetNormalized();
					Rotation = FQuat::Slerp(Rotation, Flat, 0.25).GetNormalized();
					Next.Z = FloorZ + GetLift(Rotation);
					Velocity.Z = 0.0;
					if (Step == MotionFrames - 1 || (FVector::DotProduct(Rotation.RotateVector(Fragment.SheetNormal), Target) > 0.998
						&& Velocity.SizeSquared() < 9.0 && Angular.SizeSquared() < 0.09))
					{
						Fragment.Poses.Emplace(Flat, FVector(Next.X, Next.Y, FloorZ + GetLift(Flat)));
						break;
					}
				}
				bTouched = true;
			}
			Position = Next;
			Fragment.Poses.Emplace(Rotation, Position);
		}
	}
	Prop.BakedRound = Round;
}

void FMapBreakables::SetBroken(FProp& Prop, bool bBroken)
{
	if (Prop.bBroken == bBroken)
	{
		return;
	}
	Prop.bBroken = bBroken;
	for (const FSource& Source : Prop.Sources)
	{
		if (UStaticMeshComponent* Component = Source.Component.Get())
		{
			const bool bShow = Source.bReveal ? bBroken : !bBroken;
			Component->SetVisibility(bShow && Source.bVisible);
			Component->SetCollisionEnabled(!Source.bReveal && bShow ? Source.Collision : ECollisionEnabled::NoCollision);
		}
	}
	for (const FFragment& Fragment : Prop.Fragments)
	{
		if (UStaticMeshComponent* Component = Fragment.Component.Get())
		{
			Component->SetVisibility(bBroken);
		}
	}
}

void FMapBreakables::Sample(double Tick)
{
	if (RoundStarts.IsEmpty() || !FMath::IsFinite(Tick) || Tick == LastTick)
	{
		return;
	}
	AC2UMapActor* Owner = MapOwner.Get();
	if (!Owner)
	{
		return;
	}
	const int32 Round = Algo::UpperBoundBy(RoundStarts, Tick, [](int32 Start) { return static_cast<double>(Start); }) - 1;
	for (FProp& Prop : Props)
	{
		const bool bBroken = !Prop.bDisabled && !Prop.Fragments.IsEmpty() && Prop.Breaks.IsValidIndex(Round)
			&& Prop.Breaks[Round] && Tick >= Prop.Breaks[Round]->Tick;
		SetBroken(Prop, bBroken);
		if (!bBroken)
		{
			continue;
		}
		if (Prop.BakedRound != Round)
		{
			BakeMotion(*Owner, Prop, Round);
		}
		const double Frame = (Tick - Prop.Breaks[Round]->Tick) * MotionHz / TickRate;
		const double PreviousFrame = LastRound == Round ? (LastTick - Prop.Breaks[Round]->Tick) * MotionHz / TickRate : -1.0;
		for (const FFragment& Fragment : Prop.Fragments)
		{
			UStaticMeshComponent* Component = Fragment.Component.Get();
			if (!Component || Fragment.Poses.IsEmpty() || (PreviousFrame >= Fragment.Poses.Num() - 1 && Frame >= Fragment.Poses.Num() - 1))
			{
				continue;
			}
			const double Clamped = FMath::Clamp(Frame, 0.0, static_cast<double>(Fragment.Poses.Num() - 1));
			const int32 Index = FMath::FloorToInt(Clamped);
			FTransform Pose = Fragment.Poses[Index];
			if (Fragment.Poses.IsValidIndex(Index + 1))
			{
				Pose.Blend(Fragment.Poses[Index], Fragment.Poses[Index + 1], Clamped - Index);
			}
			Component->SetWorldTransform(Pose, false, nullptr, ETeleportType::TeleportPhysics);
		}
	}
	LastRound = Round;
	LastTick = Tick;
}

void FMapBreakables::Clear()
{
	for (FProp& Prop : Props)
	{
		for (const FFragment& Fragment : Prop.Fragments)
		{
			if (UStaticMeshComponent* Component = Fragment.Component.Get())
			{
				Component->DestroyComponent();
			}
		}
	}
	Props.Reset();
	NodeBindings.Reset();
	MeshIndices.Reset();
	HiddenNodes.Reset();
	RoundStarts.Reset();
	MapOwner.Reset();
}
} // namespace C2U
