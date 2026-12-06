// Copyright Epic Games, Inc. All Rights Reserved.

// RammsStreamMeshBlocks.cpp -- see the header for the format.

#include "RammsStreamMeshBlocks.h"

#include "Dom/JsonObject.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"

const TCHAR* RammsMeshBlocks::FormatV1 = TEXT("mesh_blocks_v1");

namespace
{
	TSharedPtr<FJsonObject> ReadMetadata(const FRammsStreamMessage& Message)
	{
		TSharedPtr<FJsonObject> Json;
		if (Message.Metadata.Num() == 0)
		{
			return Json;
		}
		const FString Text = Message.GetMetadataString();
		const TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(Text);
		FJsonSerializer::Deserialize(Reader, Json);
		return Json;
	}

	template <typename T>
	T ReadLE(const uint8* Data)
	{
		T Value;
		FMemory::Memcpy(&Value, Data, sizeof(T)); // the wire is little-endian, and so is every target RAMMS builds for
		return Value;
	}

	constexpr int32 RecordHeaderBytes = 10; // int16 x 3, uint16 n, uint16 t
	constexpr int32 BytesPerVertex = 11;	// uint16 x 3 + uint8 x 3 + int8 x 2
	constexpr int32 BytesPerTriangle = 6;	// uint16 x 3
} // namespace

FVector3f RammsMeshBlocks::OctDecode(int8 X, int8 Y)
{
	float Nx = X / 127.0f;
	float Ny = Y / 127.0f;
	const float Nz = 1.0f - FMath::Abs(Nx) - FMath::Abs(Ny);
	const float T = FMath::Max(-Nz, 0.0f);
	Nx -= T * (Nx >= 0.0f ? 1.0f : -1.0f);
	Ny -= T * (Ny >= 0.0f ? 1.0f : -1.0f);
	return FVector3f(Nx, Ny, Nz).GetSafeNormal(UE_SMALL_NUMBER, FVector3f::UpVector);
}

bool RammsMeshBlocks::ParseInfo(const FRammsStreamMessage& Message, FRammsMeshBlocksInfo& OutInfo, FString& OutError)
{
	if (Message.Header.MessageType != ERammsStreamMessageType::MeshBlocks)
	{
		OutError = FString::Printf(TEXT("message type 0x%02X is not MESH_BLOCKS"), static_cast<uint8>(Message.Header.MessageType));
		return false;
	}
	if (Message.Header.GetCompression() != ERammsStreamCompression::None)
	{
		OutError = TEXT("a compressed MESH_BLOCKS payload is not supported");
		return false;
	}
	const TSharedPtr<FJsonObject> Json = ReadMetadata(Message);
	if (!Json.IsValid())
	{
		OutError = TEXT("no readable metadata");
		return false;
	}
	OutInfo = FRammsMeshBlocksInfo();
	Json->TryGetStringField(TEXT("format"), OutInfo.Format);
	if (!OutInfo.Format.IsEmpty() && OutInfo.Format != FormatV1)
	{
		OutError = FString::Printf(TEXT("format '%s' is not %s"), *OutInfo.Format, FormatV1);
		return false;
	}
	Json->TryGetStringField(TEXT("layer"), OutInfo.Layer);
	Json->TryGetStringField(TEXT("frame"), OutInfo.Frame);
	Json->TryGetStringField(TEXT("source"), OutInfo.Source);
	Json->TryGetNumberField(TEXT("voxel_size"), OutInfo.VoxelSize);
	Json->TryGetNumberField(TEXT("epoch"), OutInfo.Epoch);
	Json->TryGetBoolField(TEXT("clear"), OutInfo.bClear);
	Json->TryGetNumberField(TEXT("part"), OutInfo.Part);
	Json->TryGetNumberField(TEXT("parts"), OutInfo.Parts);
	if (!Json->TryGetNumberField(TEXT("block_size"), OutInfo.BlockSize) || !(OutInfo.BlockSize > 0.0))
	{
		OutError = TEXT("metadata has no positive block_size");
		return false;
	}
	if (!Json->TryGetNumberField(TEXT("blocks"), OutInfo.Blocks))
	{
		OutInfo.Blocks = -1; // not stated: take what the payload holds
	}
	return true;
}

bool RammsMeshBlocks::DecodePayload(TConstArrayView<uint8> Payload, double BlockSize, int32 ExpectedBlocks,
	TArray<FRammsMeshBlock>& OutBlocks, FString& OutError)
{
	OutBlocks.Reset();
	const uint8* Data = Payload.GetData();
	const int64	 Size = Payload.Num();
	int64		 Off = 0;
	while (Off < Size && (ExpectedBlocks < 0 || OutBlocks.Num() < ExpectedBlocks))
	{
		if (Off + RecordHeaderBytes > Size)
		{
			OutError = FString::Printf(TEXT("block %d: header cut short at byte %lld"), OutBlocks.Num(), Off);
			return false;
		}
		FRammsMeshBlock& Block = OutBlocks.AddDefaulted_GetRef();
		Block.Index = FIntVector(ReadLE<int16>(Data + Off), ReadLE<int16>(Data + Off + 2), ReadLE<int16>(Data + Off + 4));
		const int32 N = ReadLE<uint16>(Data + Off + 6);
		const int32 T = ReadLE<uint16>(Data + Off + 8);
		Off += RecordHeaderBytes;
		if (N == 0)
		{
			if (T != 0)
			{
				// A removal is n = 0 and t = 0: triangles with no vertices are a malformed record.
				OutError = FString::Printf(TEXT("block (%d, %d, %d): %d triangles but no vertices"),
					Block.Index.X, Block.Index.Y, Block.Index.Z, T);
				return false;
			}
			continue; // removed
		}
		const int64 Need = int64(N) * BytesPerVertex + int64(T) * BytesPerTriangle;
		if (Off + Need > Size)
		{
			OutError = FString::Printf(TEXT("block (%d, %d, %d): needs %lld bytes, %lld left"),
				Block.Index.X, Block.Index.Y, Block.Index.Z, Need, Size - Off);
			return false;
		}
		const FVector3d Corner = FVector3d(Block.Index) * BlockSize;
		const double	Scale = 2.0 * BlockSize / 65535.0;
		Block.Positions.SetNumUninitialized(N);
		for (int32 i = 0; i < N; ++i, Off += 6)
		{
			const FVector3d Q(ReadLE<uint16>(Data + Off), ReadLE<uint16>(Data + Off + 2), ReadLE<uint16>(Data + Off + 4));
			Block.Positions[i] = FVector3f(Corner + Q * Scale - FVector3d(0.5 * BlockSize));
		}
		Block.Colors.SetNumUninitialized(N);
		for (int32 i = 0; i < N; ++i, Off += 3)
		{
			Block.Colors[i] = FColor(Data[Off], Data[Off + 1], Data[Off + 2], 255);
		}
		Block.Normals.SetNumUninitialized(N);
		for (int32 i = 0; i < N; ++i, Off += 2)
		{
			Block.Normals[i] = OctDecode(static_cast<int8>(Data[Off]), static_cast<int8>(Data[Off + 1]));
		}
		Block.Triangles.SetNumUninitialized(T * 3);
		for (int32 i = 0; i < T * 3; ++i, Off += 2)
		{
			const uint16 V = ReadLE<uint16>(Data + Off);
			if (V >= N)
			{
				OutError = FString::Printf(TEXT("block (%d, %d, %d): a triangle refers to vertex %d of %d"),
					Block.Index.X, Block.Index.Y, Block.Index.Z, V, N);
				return false;
			}
			Block.Triangles[i] = V;
		}
	}
	if (ExpectedBlocks >= 0 && OutBlocks.Num() != ExpectedBlocks)
	{
		OutError = FString::Printf(TEXT("%d blocks in the payload, the metadata says %d"), OutBlocks.Num(), ExpectedBlocks);
		return false;
	}
	if (Off != Size)
	{
		OutError = FString::Printf(TEXT("%lld bytes left after %d blocks"), Size - Off, OutBlocks.Num());
		return false;
	}
	return true;
}

bool RammsMeshBlocks::Decode(const FRammsStreamMessage& Message, FRammsMeshBlocksInfo& OutInfo,
	TArray<FRammsMeshBlock>& OutBlocks, FString& OutError)
{
	return ParseInfo(Message, OutInfo, OutError)
		&& DecodePayload(Message.Payload, OutInfo.BlockSize, OutInfo.Blocks, OutBlocks, OutError);
}

bool RammsMeshBlocks::ParsePose(const FRammsStreamMessage& Message, FRammsMapPose& OutPose)
{
	if (Message.Header.MessageType != ERammsStreamMessageType::MetadataOnly)
	{
		return false;
	}
	const TSharedPtr<FJsonObject> Json = ReadMetadata(Message);
	FString						  Type;
	if (!Json.IsValid() || !Json->TryGetStringField(TEXT("type"), Type) || Type != TEXT("pose"))
	{
		return false;
	}
	const TArray<TSharedPtr<FJsonValue>>* Position = nullptr;
	const TArray<TSharedPtr<FJsonValue>>* Orientation = nullptr;
	if (!Json->TryGetArrayField(TEXT("position"), Position) || Position->Num() != 3
		|| !Json->TryGetArrayField(TEXT("orientation"), Orientation) || Orientation->Num() != 4)
	{
		return false;
	}
	// Every component a finite number, and a quaternion that has a direction: anything else is refused
	// rather than read as 0 or as no rotation.
	double P[3];
	double Q[4];
	auto   Number = [](const TSharedPtr<FJsonValue>& Value, double& Out) {
		return Value.IsValid() && Value->Type == EJson::Number && FMath::IsFinite(Out = Value->AsNumber());
	};
	for (int32 I = 0; I < 3; ++I)
	{
		if (!Number((*Position)[I], P[I]))
		{
			return false;
		}
	}
	for (int32 I = 0; I < 4; ++I)
	{
		if (!Number((*Orientation)[I], Q[I]))
		{
			return false;
		}
	}
	const FQuat4d Rotation(Q[0], Q[1], Q[2], Q[3]);
	if (Rotation.SizeSquared() < 1e-12)
	{
		return false;
	}
	OutPose = FRammsMapPose();
	Json->TryGetStringField(TEXT("layer"), OutPose.Layer);
	Json->TryGetStringField(TEXT("frame"), OutPose.Frame);
	Json->TryGetStringField(TEXT("child_frame"), OutPose.ChildFrame);
	OutPose.Position = FVector3d(P[0], P[1], P[2]);
	OutPose.Orientation = Rotation.GetNormalized();
	return true;
}
