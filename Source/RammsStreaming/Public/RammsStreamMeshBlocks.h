// Copyright Epic Games, Inc. All Rights Reserved.

// RammsStreamMeshBlocks.h
//
// MESH_BLOCKS (0x07): a map's surface sent a block at a time, and the map's pose messages.
//
// A map such as nvblox's is a grid of cubic blocks, each holding the triangles of the surface inside
// it. One message carries any number of blocks; a block sent again replaces the one the receiver
// has, and a block with no vertices removes it. Coordinates are in the map's frame ("frame" in the
// metadata, e.g. "odom") in ROS's convention -- metres, right-handed, x forward, y left, z up -- and
// are decoded here as sent; converting to UE's convention is the receiver's job.
//
// The payload is the blocks one after another, little-endian, no padding:
//   int16  ix, iy, iz      block index; the block's low corner is index * block_size
//   uint16 n               vertex count (0, with t = 0: the block is removed)
//   uint16 t               triangle count
//   uint16 position[n][3]  p = corner + (q / 65535 * 2 - 0.5) * block_size
//   uint8  colour[n][3]    RGB
//   int8   normal[n][2]    octahedral, each component / 127
//   uint16 triangle[t][3]  indices into the block's vertices, counter-clockwise seen from the side
//                          the normals point to, in the right-handed frame
//
// ramms-tools' ramms_tools.streaming.meshblocks is the reference implementation; both test against
// the same golden bytes (its tests/fixtures/mesh_blocks_golden.bin). The README's "Mesh blocks"
// section has the metadata and the pose message.

#pragma once

#include "CoreMinimal.h"
#include "RammsStreamProtocol.h"

/** One decoded block. Positions and normals are in the map's frame, ROS convention. */
struct RAMMSSTREAMING_API FRammsMeshBlock
{
	FIntVector		  Index = FIntVector::ZeroValue;
	TArray<FVector3f> Positions; // metres
	TArray<FColor>	  Colors;	 // RGB, alpha 255
	TArray<FVector3f> Normals;	 // unit
	TArray<uint16>	  Triangles; // three per triangle, into Positions

	bool IsRemoval() const { return Positions.Num() == 0; }
};

/** A MESH_BLOCKS message's metadata. */
struct RAMMSSTREAMING_API FRammsMeshBlocksInfo
{
	FString Format;
	FString Layer = TEXT("mesh");
	FString Frame = TEXT("odom");
	FString Source;
	double	BlockSize = 0.0; // metres
	double	VoxelSize = 0.0; // metres; 0 when not sent
	int64	Epoch = 0;
	bool	bClear = false;
	int32	Blocks = 0;
	int32	Part = 1;
	int32	Parts = 1;
};

/** A METADATA_ONLY message with "type": "pose": ChildFrame's pose in Frame, ROS convention. */
struct RAMMSSTREAMING_API FRammsMapPose
{
	FString Layer = TEXT("mesh");
	FString Frame = TEXT("odom");
	FString ChildFrame = TEXT("base_link");
	FVector3d Position = FVector3d::ZeroVector; // metres
	FQuat4d	  Orientation = FQuat4d::Identity;  // x, y, z, w
};

namespace RammsMeshBlocks
{
	/** The channel maps are sent on unless a sender says otherwise. */
	inline constexpr int32 DefaultChannel = 200;

	/** The format string a MESH_BLOCKS message's metadata carries. */
	RAMMSSTREAMING_API extern const TCHAR* FormatV1;

	/** Read a MESH_BLOCKS message's metadata. False (with a reason) if it is not one this can read. */
	RAMMSSTREAMING_API bool ParseInfo(const FRammsStreamMessage& Message, FRammsMeshBlocksInfo& OutInfo, FString& OutError);

	/** Decode a payload of blocks. False (with a reason) if it is cut short, has bytes left over, or a
	 *  triangle refers to a vertex its block does not have; ExpectedBlocks < 0 skips the count check. */
	RAMMSSTREAMING_API bool DecodePayload(TConstArrayView<uint8> Payload, double BlockSize, int32 ExpectedBlocks,
		TArray<FRammsMeshBlock>& OutBlocks, FString& OutError);

	/** ParseInfo then DecodePayload. Safe to call off the game thread. */
	RAMMSSTREAMING_API bool Decode(const FRammsStreamMessage& Message, FRammsMeshBlocksInfo& OutInfo,
		TArray<FRammsMeshBlock>& OutBlocks, FString& OutError);

	/** Read a pose message (METADATA_ONLY, "type": "pose"). False if the message is not one. */
	RAMMSSTREAMING_API bool ParsePose(const FRammsStreamMessage& Message, FRammsMapPose& OutPose);

	/** An octahedral-encoded normal to a unit vector. */
	RAMMSSTREAMING_API FVector3f OctDecode(int8 X, int8 Y);
} // namespace RammsMeshBlocks
