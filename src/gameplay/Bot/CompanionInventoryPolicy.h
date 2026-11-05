#ifndef COMPANION_INVENTORY_POLICY_H
#define COMPANION_INVENTORY_POLICY_H

#include <cstdint>

namespace CompanionInventory
{
    enum class Step { None, Sell, Deposit, Expand };

    inline bool SellUncommon(uint32_t quality, bool professionUseful)
    {
        return quality == 2 && !professionUseful;
    }

    inline bool ShareRareOrEpic(uint32_t quality)
    {
        return quality == 3 || quality == 4;
    }

    inline Step Next(bool full, bool salePending, bool depositPending)
    {
        if (!full)
            return Step::None;
        if (salePending)
            return Step::Sell;
        if (depositPending)
            return Step::Deposit;
        return Step::Expand;
    }

    inline bool BuyBags(bool requested, Step step)
    {
        return requested || step == Step::Expand;
    }
}

#endif
