// SPDX-FileCopyrightText: Azahar Emulator Project
// Copyright(c) 2026: PalindromicBreadLoaf(palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

namespace brls
{

struct StereoMenuParams
{
    int depth = 0;
    bool labo      = false;
    int sizePercent = 100;
    int xShiftPercent = 0;
    int yShiftPercent = 0;

    bool operator==(const StereoMenuParams& o) const
    {
        return depth == o.depth && labo == o.labo && sizePercent == o.sizePercent && xShiftPercent == o.xShiftPercent &&
               yShiftPercent == o.yShiftPercent;
    }
};

// Renders the UI once per eye.
void setStereoMenu(bool enabled, const StereoMenuParams& params);

bool isStereoMenuActive();

void stereoMenuTouchToUi(float& x, float& y);

} // namespace brls
