
#pragma once

namespace Policy {
constexpr short Success = 0;
constexpr short Unreachable = 1;
constexpr short ServerError = 2;
constexpr short Internal = 3;
constexpr short InvalidLogin = 4;
constexpr short NotValidated = 5;
constexpr short Cancelled = 6;
constexpr short NoEntitlement = 7;
constexpr short InvalidCode = 8;

constexpr int NoSocket = 2;
constexpr int NotResolved = 4;
constexpr int NotConnected = 5;
constexpr int TimedOut = 6;
constexpr int Broken = 7;
constexpr int Stopped = 8;
constexpr int HttpError = 9;
constexpr int HttpUnauthorized = 10;
constexpr int NotHttp = 13;
constexpr int TooManyLogins = 455;

constexpr unsigned kDelays[] = {1000, 2000, 4000, 8000};
constexpr unsigned kRetries = sizeof(kDelays) / sizeof(kDelays[0]);
constexpr unsigned kSteadyDelay = 20000;
constexpr unsigned kBudget = 900000;

constexpr bool Temporary(short result) {
    return result == Unreachable || result == ServerError || result == Internal;
}

// HTTP 455, with no reason phrase, is how pollinator.spore.com turns a login away after a few quick ones. Measured on
// 2026-11-16 and 2026-12-26: it lets three logins in within about eleven minutes and counts only those that
// worked, so asking it meanwhile does not make the wait longer. NotHttp is retried too: the game's status line reader
// also reports it when the connection ends before the first byte of the answer (the read returns 0).
constexpr bool Retried(short result, int transport, int status) {
    return Temporary(result) && (transport != HttpError || status >= 500 || status == TooManyLogins);
}

// retried counts the retries of this login so far; elapsed is the time since it began.
constexpr unsigned Delay(short result, int transport, int status, unsigned retried, unsigned elapsed) {
    if (!Retried(result, transport, status))
        return 0;
    unsigned delay = status == TooManyLogins || retried >= kRetries ? kSteadyDelay : kDelays[retried];
    return elapsed <= kBudget && delay <= kBudget - elapsed ? delay : 0;
}
}

