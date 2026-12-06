// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

// interaction_rt.hlsl in a view that is not its frame's main one: a hard shadow in place, no light target (R17).

#define RT_HARD 1
#include "interaction_rt.hlsl"
