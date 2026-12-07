// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "RenderGraphBlackboard.h"
#include "RenderGraphDefinitions.h"

/**
 * The indirect diffuse lighting of the frame's first view, as the Lumen final gather hands it to the diffuse
 * indirect composite: lighting to be multiplied by the diffuse colour, in scene colour (pre-exposed) units,
 * at scene texture resolution. Put on the render graph blackboard so that debugging code outside of the
 * renderer (a scene view extension) can show the indirect light alone.
 */
struct FDiffuseIndirectVisualizeData
{
	/** Texture2DArray, slice 0 is the lighting of the first closure. Null when the view has no Lumen final gather. */
	FRDGTextureRef LumenDiffuseIndirect = nullptr;
};

RDG_REGISTER_BLACKBOARD_STRUCT(FDiffuseIndirectVisualizeData);
