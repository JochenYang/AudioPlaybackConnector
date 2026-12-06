#pragma once

// Runtime-overridable timing knobs for the connect path.
//
// These were compile-time constants, which made parameter sweeps impractical:
// testing "is the 3s cooldown actually helping?" meant editing a constant and
// rebuilding between every data point. They are environment-overridable now so
// one binary can cover a whole sweep:
//
//   set APBC_COOLDOWN_MS=0 && x64\Release\AudioPlaybackConnector64.exe
//
// Unset (or malformed, or negative) falls back to the built-in default, so
// nothing changes for normal users. The effective values are echoed once per
// run into the trace log, so a captured log always states the settings that
// produced it.
namespace tunables
{
	// Parse a non-negative decimal millisecond count. Anything unexpected
	// (unset, empty, non-numeric, negative, trailing garbage, overflow) yields
	// `fallback` rather than an error: these knobs exist for diagnosis and must
	// never be able to break startup.
	inline std::chrono::milliseconds ReadMs(const wchar_t* name, std::chrono::milliseconds fallback)
	{
		wchar_t buf[32]{};
		const auto n = GetEnvironmentVariableW(name, buf, ARRAYSIZE(buf));
		if (n == 0 || n >= ARRAYSIZE(buf))
		{
			return fallback;
		}

		// wcstol sets errno on overflow and clamps to LONG_MAX; errno must be
		// cleared first, otherwise a stale ERANGE from unrelated earlier work
		// would silently reject a perfectly valid value.
		errno = 0;
		wchar_t* end = nullptr;
		const long value = wcstol(buf, &end, 10);
		if (end == buf || value < 0 || errno == ERANGE)
		{
			return fallback;
		}
		// Reject trailing garbage such as "500abc" instead of accepting 500:
		// a typo should be loud (fallback shows up in the trace) not silent.
		if (*end != L'\0')
		{
			return fallback;
		}
		// Ceiling of one hour. Beyond that the value is certainly a mistake,
		// and an absurd cooldown would look like a hang to the user.
		constexpr long kMaxMs = 60L * 60L * 1000L;
		if (value > kMaxMs)
		{
			return fallback;
		}
		return std::chrono::milliseconds(value);
	}

	// Blind wait between StartAsync and OpenAsync. Guards against "fake Opened"
	// on stacks (notably Realtek) that report the connection usable before the
	// audio route is actually live. Costs every device the worst device's time.
	inline std::chrono::milliseconds BlindOpenDelay()
	{
		static const auto value = ReadMs(L"APBC_BLIND_DELAY_MS", std::chrono::milliseconds(500));
		return value;
	}

	// Minimum gap between a disconnect and the next connect on the SAME device,
	// so the A2DP route can finish releasing. This is the knob the sweep is
	// mainly about: measured data suggests it may be pure added latency rather
	// than a real release window (see the trace handoff).
	inline std::chrono::milliseconds PostDisconnectCooldown()
	{
		static const auto value = ReadMs(L"APBC_COOLDOWN_MS", std::chrono::milliseconds(3000));
		return value;
	}

	// Delay before the startup / auto-reconnect attempt fires.
	inline std::chrono::milliseconds ReconnectOpenDelay()
	{
		static const auto value = ReadMs(L"APBC_RECONNECT_DELAY_MS", std::chrono::milliseconds(500));
		return value;
	}

	// Ceiling on the Opened-state wait after a successful OpenAsync.
	inline std::chrono::milliseconds OpenedWaitTimeout()
	{
		static const auto value = ReadMs(L"APBC_OPENED_TIMEOUT_MS", std::chrono::milliseconds(1500));
		return value;
	}

	// Ceiling on a single OpenAsync call before the watchdog cancels it.
	inline std::chrono::milliseconds OpenAsyncTimeout()
	{
		static const auto value = ReadMs(L"APBC_OPEN_TIMEOUT_MS", std::chrono::milliseconds(5000));
		return value;
	}

	// Whether to run the firmware flush before connecting. Default on (historical
	// behaviour). Set APBC_FLUSH=0 to skip it.
	//
	// Why this is worth a knob despite costing only 2-4 ms: the flush creates and
	// immediately closes a throwaway AudioPlaybackConnection. That is a real poke
	// at the A2DP endpoint, and its cost may land on the NEXT step rather than
	// inside the flush itself. Measured logs show OpenAsync varying 1154-3524 ms
	// with identical settings, so the only way to tell whether the flush is part
	// of that spread is to remove it and compare.
	inline bool FirmwareFlushEnabled()
	{
		static const bool enabled = []
		{
			wchar_t buf[8]{};
			const auto n = GetEnvironmentVariableW(L"APBC_FLUSH", buf, ARRAYSIZE(buf));
			if (n == 0)
			{
				return true; // default: keep the historical behaviour
			}
			return !(buf[0] == L'0' && buf[1] == L'\0');
		}();
		return enabled;
	}
}
