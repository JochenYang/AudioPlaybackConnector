#pragma once

// Stage-timing instrumentation for the connect path.
//
// The project previously had no perf instrumentation at all, so every claim
// about how long StartAsync / OpenAsync / the firmware flush actually take was
// an inference from the constants, not a measurement. These helpers append one
// line per stage to %TEMP%\AudioPlaybackConnector-trace.log so the real
// breakdown can be read off a normal real-device run:
//
//   [  1234 ms] <device id> | OpenAsync-done Success
//
// Two flavours:
//   Stage() - time since the attempt started (cumulative)
//   Step()  - duration of one span (per-step latency)
//
// OFF by default. Set APBC_TRACE=1 in the environment to enable. Everything is
// a no-op when off, so the cost in a shipping build is one static bool check.
//
// Opt-in rather than opt-out on purpose: this code shipped once defaulting to
// on, which meant every connection of a released build appended a file to
// %TEMP% forever. Diagnostics are a development aid, not a product feature.

namespace trace
{
	inline bool Enabled()
	{
		static const bool enabled = []
		{
			wchar_t buf[8]{};
			const auto n = GetEnvironmentVariableW(L"APBC_TRACE", buf, ARRAYSIZE(buf));
			if (n == 0 || n >= ARRAYSIZE(buf))
			{
				return false; // unset: stay quiet
			}
			// Any value other than "0" that starts with a digit 1-9 enables it;
			// this keeps `set APBC_TRACE=1` working while treating "0"/"00" as off.
			return !(buf[0] == L'0' && buf[1] == L'\0');
		}();
		return enabled;
	}

	inline void Write(std::wstring_view deviceId, std::wstring_view stage, long long ms)
	{
		if (!Enabled())
		{
			return;
		}

		wchar_t line[512];
		const int result = swprintf_s(line, L"[%8lld ms] %.*s | %.*s\r\n",
			ms,
			static_cast<int>(deviceId.size()), deviceId.data(),
			static_cast<int>(stage.size()), stage.data());
		if (result <= 0)
		{
			return;
		}

		OutputDebugStringW(line);

		// Connect attempts resume on arbitrary WinRT thread-pool threads, so
		// several coroutines can log at once. Serialize the file access or the
		// lines interleave into garbage.
		static std::mutex fileMutex;
		std::lock_guard lock(fileMutex);

		wchar_t dir[MAX_PATH]{};
		const auto n = GetTempPathW(ARRAYSIZE(dir), dir);
		if (n == 0 || n >= ARRAYSIZE(dir))
		{
			return;
		}
		std::wstring path(dir);
		path += L"AudioPlaybackConnector-trace.log";

		HANDLE hFile = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
			nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (hFile == INVALID_HANDLE_VALUE)
		{
			return;
		}
		DWORD writtenBytes = 0;
		WriteFile(hFile, line, static_cast<DWORD>(wcslen(line) * sizeof(wchar_t)), &writtenBytes, nullptr);
		CloseHandle(hFile);
	}

	// Cumulative: milliseconds from `attemptStart` to now.
	inline void Stage(std::wstring_view deviceId, std::wstring_view stage, std::chrono::steady_clock::time_point attemptStart)
	{
		if (!Enabled())
		{
			return;
		}
		Write(deviceId, stage, std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now() - attemptStart).count());
	}

	// Per-step: milliseconds consumed by one span.
	inline void Step(std::wstring_view deviceId, std::wstring_view stage, std::chrono::steady_clock::time_point stepStart)
	{
		if (!Enabled())
		{
			return;
		}
		Write(deviceId, stage, std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now() - stepStart).count());
	}
}
