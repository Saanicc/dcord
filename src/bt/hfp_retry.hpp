// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

struct BtHfpRetry
{
    int attempts = 0;
    bool failed = false;
    void failure(bool cancelled)
    {
        if (!cancelled) { ++attempts; failed = true; }
    }
};
