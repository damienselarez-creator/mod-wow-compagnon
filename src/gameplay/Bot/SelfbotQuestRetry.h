#ifndef PLAYERBOT_SELFBOT_QUEST_RETRY_H
#define PLAYERBOT_SELFBOT_QUEST_RETRY_H

#include <cstdint>
#include <optional>

namespace SelfbotAudit
{
    class QuestRetry
    {
    public:
        bool Observe(uint64_t fingerprint)
        {
            bool const changed = _observed && *_observed != fingerprint;
            _observed = fingerprint;
            return changed;
        }

        uint32_t Defer(uint64_t context, uint64_t now)
        {
            Reconsider(context);
            _context = context;
            if (_failures < 3)
                ++_failures;
            uint32_t const delay = _failures == 1 ? 300 : _failures == 2 ? 900 : 0;
            _retryAt = now + uint64_t(delay) * 1000;
            return delay;
        }

        bool Reconsider(uint64_t context)
        {
            if (!_failures || _context == context)
                return false;
            _failures = 0;
            _retryAt = 0;
            return true;
        }

        bool IsDeferred(uint64_t now) const { return IsWaitingForChange() || now < _retryAt; }
        bool IsWaitingForChange() const { return _failures >= 3; }
        uint32_t Failures() const { return _failures; }

    private:
        std::optional<uint64_t> _observed;
        uint64_t _context = 0;
        uint64_t _retryAt = 0;
        uint32_t _failures = 0;
    };
}

#endif
