#include "pch.h"
#include "AudioPlaybackConnector.h"

LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);
void SetupFlyout();
void SetupMenu();
winrt::fire_and_forget ConnectDevice(DevicePicker, std::wstring_view);
winrt::fire_and_forget ReconnectDeviceTask(std::wstring);
void SetupDevicePicker();
void SetupSvgIcon();
void UpdateNotifyIcon();
winrt::Windows::Foundation::IAsyncOperation<bool> WaitForConnectionStateAsync(
	winrt::Windows::Media::Audio::AudioPlaybackConnection connection,
	winrt::Windows::Media::Audio::AudioPlaybackConnectionState expectedState,
	std::chrono::milliseconds timeout,
	std::chrono::milliseconds pollInterval = std::chrono::milliseconds(50));

static std::mutex g_connMutex;
static UINT WM_UI_UPDATE = 0;
static std::unordered_set<std::wstring> g_pendingConnections;
// Per-device timestamp of the most recent disconnect. Used to enforce a
// cooldown before the next connect, so the underlying A2DP audio route has
// time to fully release. Without this, a manual disconnect followed by an
// immediate reconnect can land on a half-released endpoint that reports
// Opened but produces no audio - the "must connect twice" symptom.
static std::unordered_map<std::wstring, std::chrono::steady_clock::time_point> g_lastDisconnectTime;
// All five timing knobs below are no longer compile-time constants: they come
// from tunables:: (Tunables.hpp) so one binary can cover a parameter sweep via
// APBC_BLIND_DELAY_MS / APBC_COOLDOWN_MS / APBC_RECONNECT_DELAY_MS /
// APBC_OPENED_TIMEOUT_MS / APBC_OPEN_TIMEOUT_MS. Defaults are unchanged.
//
// What a measured trace actually showed (do not trust the older 1.7-3.5 s
// numbers that used to live in this comment): those came from attempts against
// an endpoint that was ALREADY Opened, where OpenAsync returns in 0 ms and the
// elapsed time is just the blind wait plus noise. A genuine cold connect from
// Closed costs ~1.1 s total, of which ~500 ms is the blind open delay. But
// measuring this needs state-before-StartAsync in the trace to tell the two
// cases apart; see the note on that line.
// Hard ceiling on a single OpenAsync call (tunables::OpenAsyncTimeout). Some
// Bluetooth stacks (notably Realtek) can leave OpenAsync pending indefinitely
// on driver hiccups, which would strand the device id in g_pendingConnections
// and silently dedupe every subsequent user retry (the "click does nothing"
// lockup). The watchdog cancels the op after this timeout so the outer catch
// can clean up and surface a retryable error to the UI.
// Flipped in WM_DESTROY before any cleanup begins. fire_and_forget coroutines
// running on the WinRT thread-pool check this at their earliest resumption
// point and bail out, preventing accesses to already-destroyed globals.
static bool g_shuttingDown = false;

// Marshalled UI status update. DevicePicker is a XAML object; all
// SetDisplayStatus calls originating from WinRT thread-pool coroutines go
// through WM_UI_UPDATE instead of touching the picker cross-thread.
struct UiStatusUpdate
{
	winrt::Windows::Devices::Enumeration::DeviceInformation device;
	std::wstring status;
	winrt::Windows::Devices::Enumeration::DevicePickerDisplayStatusOptions options{ winrt::Windows::Devices::Enumeration::DevicePickerDisplayStatusOptions::None };
};

// Stamp a per-device disconnect timestamp and cap the map so repeated
// external disconnects cannot grow it unboundedly.
static void StampDisconnectTime(const std::wstring& deviceId)
{
	constexpr size_t kMaxDisconnectEntries = 32;
	g_lastDisconnectTime[deviceId] = std::chrono::steady_clock::now();
	while (g_lastDisconnectTime.size() > kMaxDisconnectEntries)
	{
		auto oldest = std::min_element(g_lastDisconnectTime.begin(), g_lastDisconnectTime.end(),
			[](const auto& a, const auto& b) { return a.second < b.second; });
		if (oldest != g_lastDisconnectTime.end())
			g_lastDisconnectTime.erase(oldest);
	}
}

int APIENTRY wWinMain(_In_ HINSTANCE hInstance,
	_In_opt_ HINSTANCE hPrevInstance,
	_In_ LPWSTR    lpCmdLine,
	_In_ int       nCmdShow)
{
	UNREFERENCED_PARAMETER(hPrevInstance);
	UNREFERENCED_PARAMETER(lpCmdLine);
	UNREFERENCED_PARAMETER(nCmdShow);

	g_hInst = hInstance;

	winrt::init_apartment();

	bool supported = false;
	try
	{
		using namespace winrt::Windows::Foundation::Metadata;

		supported = ApiInformation::IsTypePresent(winrt::name_of<DesktopWindowXamlSource>()) &&
			ApiInformation::IsTypePresent(winrt::name_of<AudioPlaybackConnection>());
	}
	catch (winrt::hresult_error const&)
	{
		supported = false;
		LOG_CAUGHT_EXCEPTION();
	}
	if (!supported)
	{
		TaskDialog(nullptr, nullptr, _(L"Unsupported Operating System"), nullptr, _(L"AudioPlaybackConnector is not supported on this operating system version."), TDCBF_OK_BUTTON, TD_ERROR_ICON, nullptr);
		return EXIT_FAILURE;
	}

	WNDCLASSEXW wcex = {
		.cbSize = sizeof(wcex),
		.lpfnWndProc = WndProc,
		.hInstance = hInstance,
		.hIcon = LoadIconW(hInstance, MAKEINTRESOURCEW(IDI_AUDIOPLAYBACKCONNECTOR)),
		.hCursor = LoadCursorW(nullptr, IDC_ARROW),
		.lpszClassName = L"AudioPlaybackConnector",
		.hIconSm = wcex.hIcon
	};

	RegisterClassExW(&wcex);

	WM_UI_UPDATE = RegisterWindowMessageW(L"WM_UI_UPDATE");
	LOG_LAST_ERROR_IF(WM_UI_UPDATE == 0);

	// When parent window size is 0x0 or invisible, the dpi scale of menu is incorrect. Here we set window size to 1x1 and use WS_EX_LAYERED to make window looks like invisible.
	g_hWnd = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TOPMOST, L"AudioPlaybackConnector", nullptr, WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, hInstance, nullptr);
	FAIL_FAST_LAST_ERROR_IF_NULL(g_hWnd);
	FAIL_FAST_IF_WIN32_BOOL_FALSE(SetLayeredWindowAttributes(g_hWnd, 0, 0, LWA_ALPHA));

	DesktopWindowXamlSource desktopSource;
	auto desktopSourceNative2 = desktopSource.as<IDesktopWindowXamlSourceNative2>();
	winrt::check_hresult(desktopSourceNative2->AttachToWindow(g_hWnd));
	winrt::check_hresult(desktopSourceNative2->get_WindowHandle(&g_hWndXaml));

	g_xamlCanvas = Canvas();
	desktopSource.Content(g_xamlCanvas);

	LoadSettings();
	SetupFlyout();
	SetupMenu();
	SetupDevicePicker();
	SetupSvgIcon();

	g_nid.hWnd = g_niid.hWnd = g_hWnd;
	wcscpy_s(g_nid.szTip, _(L"AudioPlaybackConnector"));
	UpdateNotifyIcon();

	WM_TASKBAR_CREATED = RegisterWindowMessageW(L"TaskbarCreated");
	LOG_LAST_ERROR_IF(WM_TASKBAR_CREATED == 0);

	// Echo the effective timing knobs once per run so a captured trace always
	// states the settings that produced it (see Tunables.hpp for the sweep).
	trace::Write(L"-config-", L"Knobs", 0);
	trace::Write(L"-config-", L"  blind-open-delay", tunables::BlindOpenDelay().count());
	trace::Write(L"-config-", L"  post-disconnect-cooldown", tunables::PostDisconnectCooldown().count());
	trace::Write(L"-config-", L"  reconnect-delay", tunables::ReconnectOpenDelay().count());
	trace::Write(L"-config-", L"  opened-wait-timeout", tunables::OpenedWaitTimeout().count());
	trace::Write(L"-config-", L"  open-async-timeout", tunables::OpenAsyncTimeout().count());
	trace::Write(L"-config-", L"  firmware-flush-enabled", tunables::FirmwareFlushEnabled() ? 1 : 0);

	PostMessageW(g_hWnd, WM_CONNECTDEVICE, 0, 0);

	MSG msg;
	while (GetMessageW(&msg, nullptr, 0, 0))
	{
		BOOL processed = FALSE;
		winrt::check_hresult(desktopSourceNative2->PreTranslateMessage(&msg, &processed));
		if (!processed)
		{
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}
	}

	return static_cast<int>(msg.wParam);
}

LRESULT CALLBACK WndProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam)
{
	if (WM_UI_UPDATE && message == WM_UI_UPDATE)
	{
		auto p = reinterpret_cast<UiStatusUpdate*>(wParam);
		if (p)
		{
			// The embedded device can be null (e.g. a failed CreateFromIdAsync);
			// SetDisplayStatus on such input may throw, and an uncaught
			// exception in the UI thread would crash the message loop.
			try
			{
				g_devicePicker.SetDisplayStatus(p->device,
					p->status.empty() ? winrt::hstring{} : winrt::hstring(p->status),
					p->options);
			}
			catch (winrt::hresult_error const&)
			{
				LOG_CAUGHT_EXCEPTION();
			}
			catch (...)
			{
				LOG_CAUGHT_EXCEPTION();
			}
			delete p;
		}
		return 0;
	}

	switch (message)
	{
	case WM_DESTROY:
	{
		g_shuttingDown = true;
		std::vector<std::pair<DeviceInformation, AudioPlaybackConnection>> connectionsToClose;
		{
			std::lock_guard<std::mutex> lock(g_connMutex);
			for (const auto& connection : g_audioPlaybackConnections)
			{
				connectionsToClose.push_back(connection.second);
			}
			// SaveSettings encodes the current g_reconnect flag into the JSON;
			// LoadSettings on next startup decides whether to actually reconnect.
			// Both branches were identical, collapsed to remove the dead split.
			SaveSettings();
			g_audioPlaybackConnections.clear();
			g_pendingConnections.clear();
			g_lastDisconnectTime.clear();
		}
		// Clear the picker status on the UI thread first, then close the
		// connections on a background thread so a hung Bluetooth stack cannot
		// freeze the shutdown path. The coroutine touches no globals.
		for (const auto& connection : connectionsToClose)
		{
			g_devicePicker.SetDisplayStatus(connection.first, {}, DevicePickerDisplayStatusOptions::None);
		}
		if (!connectionsToClose.empty())
		{
			// By-value parameter rather than a capture: see the note in
			// DisconnectButtonClicked - a capturing lambda temporary dies at
			// the end of this expression and would dangle after the first
			// suspension point.
			[](std::vector<std::pair<DeviceInformation, AudioPlaybackConnection>> conns) -> winrt::fire_and_forget {
				co_await winrt::resume_background();
				for (const auto& connection : conns)
				{
					try { connection.second.Close(); }
					catch (...) { LOG_CAUGHT_EXCEPTION(); }
				}
			}(std::move(connectionsToClose));
		}
	}
		Shell_NotifyIconW(NIM_DELETE, &g_nid);
		if (g_hIconLight) { DestroyIcon(g_hIconLight); g_hIconLight = nullptr; }
		if (g_hIconDark) { DestroyIcon(g_hIconDark); g_hIconDark = nullptr; }
		PostQuitMessage(0);
		break;
	case WM_SETTINGCHANGE:
		if (lParam && CompareStringOrdinal(reinterpret_cast<LPCWCH>(lParam), -1, L"ImmersiveColorSet", -1, TRUE) == CSTR_EQUAL)
		{
			UpdateNotifyIcon();
		}
		break;
	case WM_NOTIFYICON:
		switch (LOWORD(lParam))
		{
		case NIN_SELECT:
		case NIN_KEYSELECT:
		{
			using namespace winrt::Windows::UI::Popups;

			RECT iconRect;
			auto hr = Shell_NotifyIconGetRect(&g_niid, &iconRect);
			if (FAILED(hr))
			{
				LOG_HR(hr);
				break;
			}

			auto dpi = GetDpiForWindow(hWnd);
			Rect rect = {
				static_cast<float>(iconRect.left * USER_DEFAULT_SCREEN_DPI / dpi),
				static_cast<float>(iconRect.top * USER_DEFAULT_SCREEN_DPI / dpi),
				static_cast<float>((iconRect.right - iconRect.left) * USER_DEFAULT_SCREEN_DPI / dpi),
				static_cast<float>((iconRect.bottom - iconRect.top) * USER_DEFAULT_SCREEN_DPI / dpi)
			};

			SetWindowPos(hWnd, HWND_TOPMOST, 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN), SWP_HIDEWINDOW);
			SetForegroundWindow(hWnd);
			g_devicePicker.Show(rect, Placement::Above);
		}
		break;
		case WM_RBUTTONUP: // Menu activated by mouse click
			g_menuFocusState = FocusState::Pointer;
			break;
		case WM_CONTEXTMENU:
		{
			if (g_menuFocusState == FocusState::Unfocused)
				g_menuFocusState = FocusState::Keyboard;

			auto dpi = GetDpiForWindow(hWnd);
			Point point = {
				static_cast<float>(GET_X_LPARAM(wParam) * USER_DEFAULT_SCREEN_DPI / dpi),
				static_cast<float>(GET_Y_LPARAM(wParam) * USER_DEFAULT_SCREEN_DPI / dpi)
			};

			SetWindowPos(g_hWndXaml, 0, 0, 0, 0, 0, SWP_NOZORDER | SWP_SHOWWINDOW);
			SetWindowPos(g_hWnd, HWND_TOPMOST, 0, 0, 1, 1, SWP_SHOWWINDOW);
			SetForegroundWindow(hWnd);

			g_xamlMenu.ShowAt(g_xamlCanvas, point);
		}
		break;
		}
		break;
	case WM_CONNECTDEVICE:
		if (g_reconnect)
		{
			for (const auto& i : g_lastDevices)
			{
				// Reuse the reconnect path on startup so the Bluetooth audio route
				// has time to fully release after the previous process exits.
				ReconnectDeviceTask(i);
			}
			g_lastDevices.clear();
		}
		break;
	case WM_RECONNECTDEVICE:
	{
		auto deviceIdStr = reinterpret_cast<std::wstring*>(wParam);
		if (deviceIdStr)
		{
			ReconnectDeviceTask(std::move(*deviceIdStr));
			delete deviceIdStr; // Free the allocated std::wstring
		}
	}
	break;
	default:
		if (WM_TASKBAR_CREATED && message == WM_TASKBAR_CREATED)
		{
			UpdateNotifyIcon();
		}
		return DefWindowProcW(hWnd, message, wParam, lParam);
	}
	return 0;
}

void SetupFlyout()
{
	TextBlock textBlock;
	textBlock.Text(_(L"All connections will be closed.\nExit anyway?"));
	textBlock.Margin({ 0, 0, 0, 12 });

	CheckBox checkbox;
	checkbox.IsChecked(g_reconnect);
	checkbox.Content(winrt::box_value(_(L"Reconnect on next start")));

	Button button;
	button.Content(winrt::box_value(_(L"Exit")));
	button.HorizontalAlignment(HorizontalAlignment::Right);
	// Capture the CheckBox by value: the flyout outlives this function, and a
	// reference capture would dangle once the stack-local wrapper is destroyed.
	button.Click([checkbox](const auto&, const auto&) {
		g_reconnect = checkbox.IsChecked().Value();
		PostMessageW(g_hWnd, WM_CLOSE, 0, 0);
	});

	StackPanel stackPanel;
	stackPanel.Children().Append(textBlock);
	stackPanel.Children().Append(checkbox);
	stackPanel.Children().Append(button);

	Flyout flyout;
	flyout.ShouldConstrainToRootBounds(false);
	flyout.Content(stackPanel);

	g_xamlFlyout = flyout;
}

void SetupMenu()
{
	// https://docs.microsoft.com/en-us/windows/uwp/design/style/segoe-ui-symbol-font
	FontIcon settingsIcon;
	settingsIcon.Glyph(L"\xE713");

	MenuFlyoutItem settingsItem;
	settingsItem.Text(_(L"Bluetooth Settings"));
	settingsItem.Icon(settingsIcon);
	settingsItem.Click([](const auto&, const auto&) {
		winrt::Windows::System::Launcher::LaunchUriAsync(Uri(L"ms-settings:bluetooth"));
	});

	FontIcon closeIcon;
	closeIcon.Glyph(L"\xE8BB");

	MenuFlyoutItem exitItem;
	exitItem.Text(_(L"Exit"));
	exitItem.Icon(closeIcon);
	exitItem.Click([](const auto&, const auto&) {
		{
			std::lock_guard lock(g_connMutex);
			if (g_audioPlaybackConnections.size() == 0)
			{
				PostMessageW(g_hWnd, WM_CLOSE, 0, 0);
				return;
			}
		}

		RECT iconRect;
		auto hr = Shell_NotifyIconGetRect(&g_niid, &iconRect);
		if (FAILED(hr))
		{
			LOG_HR(hr);
			return;
		}

		auto dpi = GetDpiForWindow(g_hWnd);

		SetWindowPos(g_hWnd, HWND_TOPMOST, iconRect.left, iconRect.top, 0, 0, SWP_HIDEWINDOW);
		g_xamlCanvas.Width(static_cast<float>((iconRect.right - iconRect.left) * USER_DEFAULT_SCREEN_DPI / dpi));
		g_xamlCanvas.Height(static_cast<float>((iconRect.bottom - iconRect.top) * USER_DEFAULT_SCREEN_DPI / dpi));

		g_xamlFlyout.ShowAt(g_xamlCanvas);
	});

	MenuFlyout menu;
	menu.Items().Append(settingsItem);
	menu.Items().Append(exitItem);
	menu.Opened([](const auto& sender, const auto&) {
		auto menuItems = sender.as<MenuFlyout>().Items();
		auto itemsCount = menuItems.Size();
		if (itemsCount > 0)
		{
			menuItems.GetAt(itemsCount - 1).Focus(g_menuFocusState);
		}
		g_menuFocusState = FocusState::Unfocused;
	});
	menu.Closed([](const auto&, const auto&) {
		ShowWindow(g_hWnd, SW_HIDE);
	});

	g_xamlMenu = menu;
}

winrt::Windows::Foundation::IAsyncOperation<bool> WaitForConnectionStateAsync(
	AudioPlaybackConnection connection,
	AudioPlaybackConnectionState expectedState,
	std::chrono::milliseconds timeout,
	std::chrono::milliseconds pollInterval)
{
	if (connection.State() == expectedState)
	{
		co_return true;
	}

	auto elapsed = std::chrono::milliseconds(0);
	while (elapsed < timeout)
	{
		co_await winrt::resume_after(pollInterval);
		elapsed += pollInterval;

		if (connection.State() == expectedState)
		{
			co_return true;
		}

		if (connection.State() == AudioPlaybackConnectionState::Closed)
		{
			co_return false;
		}
	}

	co_return connection.State() == expectedState;
}

winrt::fire_and_forget ConnectDevice(DevicePicker picker, DeviceInformation device)
{
	UNREFERENCED_PARAMETER(picker);
	if (g_shuttingDown) co_return;
	auto deviceId = std::wstring(device.Id());
	// Timestamp of this attempt's start; the failure cleanup uses it to tell
	// "user disconnected mid-flight" (fresh stamp, skip error) apart from
	// "attempt failed on its own" (no stamp or an older one, report error).
	const auto attemptStart = std::chrono::steady_clock::now();
	// Per-step timestamp for the trace below; moved forward after each stage.
	auto stepStart = attemptStart;
	trace::Stage(deviceId, L"attempt-start", attemptStart);
	// Marshal UI operation to main thread via PostMessage (coroutine may run on WinRT thread-pool)
	{
		auto p = new UiStatusUpdate{ device, _(L"Connecting"), DevicePickerDisplayStatusOptions::ShowProgress | DevicePickerDisplayStatusOptions::ShowDisconnectButton };
		if (!PostMessageW(g_hWnd, WM_UI_UPDATE, reinterpret_cast<WPARAM>(p), 0))
		{
			delete p;
		}
	}

	bool openRequested = false;
	std::wstring errorMessage;
	// Declared outside the try block so the failure cleanup below can check
	// map identity against this exact instance (and never close a newer one).
	AudioPlaybackConnection connection{ nullptr };

	try
	{
		{
			std::lock_guard lock(g_connMutex);
			if (g_pendingConnections.contains(deviceId))
			{
				co_return;
			}

			auto existing = g_audioPlaybackConnections.find(deviceId);
			if (existing != g_audioPlaybackConnections.end())
			{
				if (existing->second.second.State() == AudioPlaybackConnectionState::Opened)
				{
					// Marshal UI operation to main thread via PostMessage (coroutine may run on WinRT thread-pool)
					auto p = new UiStatusUpdate{ device, _(L"Connected"), DevicePickerDisplayStatusOptions::ShowDisconnectButton };
					if (!PostMessageW(g_hWnd, WM_UI_UPDATE, reinterpret_cast<WPARAM>(p), 0))
					{
						delete p;
					}
				}
				co_return;
			}

			g_pendingConnections.insert(deviceId);
		}

		// Step 1-2-3 post-disconnect cooldown (executed OUTSIDE the lock):
		// 1. Look up when this device was last disconnected.
		// 2. If still within the cooldown window, await the remaining time so
		//    the Bluetooth stack can finish releasing the prior A2DP route.
		// 3. Skipping this lets OpenAsync land on a half-released endpoint
		//    that reports Opened but routes no audio - the root cause of the
		//    "first reconnect has no sound" symptom on consumer BT chips.
		std::chrono::milliseconds remainingCooldown(0);
		{
			std::lock_guard lock(g_connMutex);
			auto it = g_lastDisconnectTime.find(deviceId);
			if (it != g_lastDisconnectTime.end())
			{
				auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
					std::chrono::steady_clock::now() - it->second);
				const auto cooldown = tunables::PostDisconnectCooldown();
				if (elapsed < cooldown)
				{
					remainingCooldown = cooldown - elapsed;
				}
				else
				{
					g_lastDisconnectTime.erase(it);
				}
			}
		}
		if (remainingCooldown.count() > 0)
		{
			co_await winrt::resume_after(remainingCooldown);
		}
		trace::Step(deviceId, L"cooldown-wait", stepStart);
		stepStart = std::chrono::steady_clock::now();

		// USB Bluetooth dongles cache A2DP endpoint state in their firmware.
		// Creating a temp connection and immediately closing it before the
		// real one prods the dongle to flush stale state from prior sessions
		// so the subsequent OpenAsync lands on a fresh internal endpoint.
		//
		// Note on measurement: the flush itself costs only 2-4 ms, which is why
		// it was originally dismissed as irrelevant. But its *side effect* lands
		// on the OpenAsync that immediately follows - creating and closing a
		// connection perturbs the A2DP endpoint this attempt is about to use.
		// So it cannot be judged by its own duration alone; APBC_FLUSH=0 exists
		// to measure whether it makes OpenAsync slower than it needs to be.
		if (tunables::FirmwareFlushEnabled())
		{
			auto flushConn = AudioPlaybackConnection::TryCreateFromId(device.Id());
			if (flushConn) flushConn.Close();
		}
		trace::Step(deviceId, L"firmware-flush", stepStart);
		stepStart = std::chrono::steady_clock::now();

		connection = AudioPlaybackConnection::TryCreateFromId(device.Id());
		trace::Step(deviceId, L"create-connection", stepStart);
		stepStart = std::chrono::steady_clock::now();
		if (connection)
		{
			{
				std::lock_guard lock(g_connMutex);
				auto [_, inserted] = g_audioPlaybackConnections.emplace(deviceId, std::pair(device, connection));
				if (!inserted)
				{
					g_pendingConnections.erase(deviceId);
					if (connection.State() == AudioPlaybackConnectionState::Opened)
					{
						// Marshal UI operation to main thread via PostMessage (coroutine may run on WinRT thread-pool)
						auto p = new UiStatusUpdate{ device, _(L"Connected"), DevicePickerDisplayStatusOptions::ShowDisconnectButton };
						if (!PostMessageW(g_hWnd, WM_UI_UPDATE, reinterpret_cast<WPARAM>(p), 0))
						{
							delete p;
						}
					}
					co_return;
				}
			}

			connection.StateChanged([](const auto& sender, const auto&) {
				auto deviceId = std::wstring(sender.DeviceId());
				std::lock_guard lock(g_connMutex);
				auto it = g_audioPlaybackConnections.find(deviceId);
				if (it == g_audioPlaybackConnections.end())
				{
					return; // Device already removed or doesn't exist
				}

				// Reject stale StateChanged events from a PREVIOUS connection
				// instance for the same device. After Close(), the old connection's
				// StateChanged(Closed) may fire asynchronously on the WinRT thread
				// pool AFTER a new connection's map entry has already been inserted.
				// Without this identity check the stale callback would wrongly erase
				// the new connection from the map and clobber its tracking state.
				if (it->second.second != sender)
				{
					return;
				}

				if (sender.State() == AudioPlaybackConnectionState::Opened)
				{
					g_pendingConnections.erase(deviceId);
					// Marshal UI operation to main thread via PostMessage (StateChanged may execute on arbitrary WinRT thread)
					auto p = new UiStatusUpdate{ it->second.first, _(L"Connected"), DevicePickerDisplayStatusOptions::ShowDisconnectButton };
					if (!PostMessageW(g_hWnd, WM_UI_UPDATE, reinterpret_cast<WPARAM>(p), 0))
					{
						delete p;
					}
				}
				else if (sender.State() == AudioPlaybackConnectionState::Closed)
				{
					g_pendingConnections.erase(deviceId);
					// Stamp the disconnect time so a follow-up connect on the
					// same device waits out tunables::PostDisconnectCooldown() for the
					// A2DP route to fully release before reopening.
					StampDisconnectTime(deviceId);
					// Marshal UI operation to main thread via PostMessage (StateChanged may execute on arbitrary WinRT thread)
					auto p = new UiStatusUpdate{ it->second.first, {}, DevicePickerDisplayStatusOptions::None };
					if (!PostMessageW(g_hWnd, WM_UI_UPDATE, reinterpret_cast<WPARAM>(p), 0))
					{
						delete p;
					}
					// Post message to main thread for delayed reconnect - avoids race condition on g_audioPlaybackConnections
					auto deviceIdAlloc = new std::wstring(deviceId);
					if (!PostMessageW(g_hWnd, WM_RECONNECTDEVICE, reinterpret_cast<WPARAM>(deviceIdAlloc), 0))
					{
						delete deviceIdAlloc;
					}
					g_audioPlaybackConnections.erase(it);
				}
			});

			try
			{
				// Record the state the endpoint is in BEFORE StartAsync. A freshly
				// created AudioPlaybackConnection can already be Opened when the OS
				// (or a previous process) left the A2DP route live; OpenAsync then
				// returns Success in ~0 ms and Opened is observed on the first poll.
				// Without this line that case is indistinguishable from a genuine
				// cold connect, which is exactly how one A/B sweep got misread.
				trace::Write(deviceId, L"state-before-StartAsync", static_cast<long long>(connection.State()));
				co_await connection.StartAsync();
				trace::Step(deviceId, L"StartAsync", stepStart);
				stepStart = std::chrono::steady_clock::now();
				co_await winrt::resume_after(tunables::BlindOpenDelay());
				trace::Step(deviceId, L"blind-open-delay", stepStart);
				stepStart = std::chrono::steady_clock::now();
				// Step 1-2-3 watchdog around OpenAsync to defeat driver hangs:
				// 1. Capture the in-flight op so we can race it.
				// 2. Spawn a fire-and-forget timer that cancels the op if it
				//    hasn't completed within tunables::OpenAsyncTimeout().
				// 3. Awaiting a cancelled op throws hresult_canceled, which the
				//    outer catch turns into a retryable error - critical for
				//    breaking the "next click does nothing" lockup caused by a
				//    coroutine stuck on a non-responsive Bluetooth stack.
				auto openOp = connection.OpenAsync();
				[](winrt::Windows::Foundation::IAsyncOperation<AudioPlaybackConnectionOpenResult> op) -> winrt::fire_and_forget {
					co_await winrt::resume_after(tunables::OpenAsyncTimeout());
					if (op.Status() == winrt::Windows::Foundation::AsyncStatus::Started)
					{
						op.Cancel();
					}
				}(openOp);
				auto result = co_await openOp;
				trace::Step(deviceId, L"OpenAsync", stepStart);
				stepStart = std::chrono::steady_clock::now();
				trace::Write(deviceId, L"OpenAsync-status", static_cast<long long>(result.Status()));

				switch (result.Status())
				{
				case AudioPlaybackConnectionOpenResultStatus::Success:
				{
					// Braces are required: `opened` is initialized after statements in
					// this case, and the following case labels would otherwise jump
					// across its initialization (C2360).
					openRequested = true;
					const bool opened = co_await WaitForConnectionStateAsync(connection, AudioPlaybackConnectionState::Opened, tunables::OpenedWaitTimeout());
					trace::Step(deviceId, L"wait-for-Opened", stepStart);
					trace::Write(deviceId, L"Opened-observed", opened ? 1 : 0);
					// Cumulative cost of the whole successful attempt - compare
					// against TOTAL-to-failure to see what the blind waits cost.
					trace::Stage(deviceId, opened ? L"TOTAL-to-Connected" : L"TOTAL-to-no-Opened", attemptStart);
					if (opened)
					{
						std::lock_guard lock(g_connMutex);
						// The user may have disconnected this device while the open
						// was in flight; only update the UI if the map still holds
						// THIS connection instance, not a newer one.
						auto it = g_audioPlaybackConnections.find(deviceId);
						if (it != g_audioPlaybackConnections.end() && it->second.second == connection)
						{
							g_pendingConnections.erase(deviceId);
							// Successful open clears any stale cooldown stamp so a
							// later disconnect+reconnect cycle restarts the timer.
							g_lastDisconnectTime.erase(deviceId);
							// Marshal UI operation to main thread via PostMessage (coroutine may run on WinRT thread-pool)
							auto p = new UiStatusUpdate{ device, _(L"Connected"), DevicePickerDisplayStatusOptions::ShowDisconnectButton };
							if (!PostMessageW(g_hWnd, WM_UI_UPDATE, reinterpret_cast<WPARAM>(p), 0))
							{
								delete p;
							}
						}
						else
						{
							// Stale attempt: drop the pending flag but keep the UI
							// state owned by the current connection.
							g_pendingConnections.erase(deviceId);
						}
					}
					else
					{
						// Step 1-2-3 fallback when Opened is not observed in time:
						// 1. Mark the attempt as failed so the outer cleanup runs.
						// 2. Surface a retryable error instead of leaving "Connecting".
						// 3. Cleanup will Close() the half-open connection, which
						//    fires StateChanged Closed and triggers auto-reconnect.
						openRequested = false;
						errorMessage = _(L"The request timed out");
					}
					break;
				}
				case AudioPlaybackConnectionOpenResultStatus::RequestTimedOut:
					errorMessage = _(L"The request timed out");
					break;
				case AudioPlaybackConnectionOpenResultStatus::DeniedBySystem:
					errorMessage = _(L"The operation was denied by the system");
					break;
				case AudioPlaybackConnectionOpenResultStatus::UnknownFailure:
					winrt::throw_hresult(result.ExtendedError());
					break;
				}
			}
			catch (...)
			{
				// OpenAsync or StartAsync threw an exception - clean up the map entry before propagating.
				//
				// Close() is called with g_connMutex RELEASED. Some Bluetooth stacks fire
				// StateChanged synchronously from inside Close(); that handler also takes
				// g_connMutex, so closing while holding it self-deadlocks the calling thread
				// and strands the device id in g_pendingConnections forever - which silently
				// dedupes every later click on that device (the "tray icon does nothing"
				// lockup). Same hazard already fixed for the disconnect and shutdown paths
				// in c7554f5; these two error paths were missed.
				AudioPlaybackConnection connectionToClose{ nullptr };
				{
					std::lock_guard lock(g_connMutex);
					g_pendingConnections.erase(deviceId);
					auto it = g_audioPlaybackConnections.find(deviceId);
					// Identity check: never tear down a newer connection the user has
					// already created while this attempt was failing.
					if (it != g_audioPlaybackConnections.end() && it->second.second == connection)
					{
						connectionToClose = it->second.second;
						g_audioPlaybackConnections.erase(it);
					}
				}
				if (connectionToClose)
				{
					try {
						connectionToClose.Close();
					} catch (...) {
						// Log but don't let Close failure mask the original exception
						LOG_CAUGHT_EXCEPTION();
					}
				}
				throw; // re-throw to let outer catch handle error message display
			}
		}
		else
		{
			errorMessage = _(L"Unknown error");
			// connection == nullptr means TryCreateFromId failed, so no map
			// entry can exist and there is no identity ambiguity: surface the
			// retryable error right away instead of leaving "Connecting" up.
			auto p = new UiStatusUpdate{ device, errorMessage, DevicePickerDisplayStatusOptions::ShowRetryButton };
			if (!PostMessageW(g_hWnd, WM_UI_UPDATE, reinterpret_cast<WPARAM>(p), 0))
			{
				delete p;
			}
		}
	}
	catch (winrt::hresult_error const& ex)
	{
		// Guard the swprintf retry loop with a hard upper bound so a format
		// error (e.g. malformed UTF-16 in the error message) that causes
		// swprintf to keep returning -1 won't balloon the buffer to OOM.
		errorMessage.resize(64);
		constexpr size_t kMaxErrorSize = 8192;
		while (true)
		{
			auto result = swprintf(errorMessage.data(), errorMessage.size(), L"%s (0x%08X)", ex.message().c_str(), static_cast<uint32_t>(ex.code()));
			if (result < 0)
			{
				if (errorMessage.size() >= kMaxErrorSize)
				{
					// Fallback: at least emit the error code so diagnostics aren't lost
					errorMessage = L"System error (0x00000000)";
					swprintf(errorMessage.data(), errorMessage.size(), L"System error (0x%08X)", static_cast<uint32_t>(ex.code()));
					errorMessage.resize(wcslen(errorMessage.data()));
					break;
				}
				errorMessage.resize(errorMessage.size() * 2);
			}
			else
			{
				errorMessage.resize(result);
				break;
			}
		}
		LOG_CAUGHT_EXCEPTION();
	}
	catch (...)
	{
		// Belt-and-braces: an exception that is not a winrt::hresult_error
		// escaping a fire_and_forget coroutine would terminate the process.
		LOG_CAUGHT_EXCEPTION();
		errorMessage = _(L"Unknown error");
	}

	if (!openRequested)
	{
		trace::Stage(deviceId, L"TOTAL-to-failure", attemptStart);

		// Close() MUST run with g_connMutex released. A synchronous StateChanged
		// raised from inside Close() re-enters this file's handler, which locks
		// g_connMutex - doing it under the lock self-deadlocks and leaves the
		// device id stuck in g_pendingConnections. See c7554f5 and the note in
		// the inner catch above.
		AudioPlaybackConnection connectionToClose{ nullptr };
		bool reportError = false;
		{
			std::lock_guard lock(g_connMutex);
			g_pendingConnections.erase(deviceId);
			auto it = g_audioPlaybackConnections.find(deviceId);
			// Only tear down and report the error if the map still holds THIS
			// connection instance. A stale failure must not close or clobber the
			// UI state of a connection the user has since created (fast
			// disconnect -> reconnect race).
			if (it != g_audioPlaybackConnections.end() && it->second.second == connection)
			{
				connectionToClose = it->second.second;
				g_audioPlaybackConnections.erase(it);
				reportError = true;
			}
			else if (it == g_audioPlaybackConnections.end() && connection)
			{
				// Map entry gone but the connection was created: either the inner
				// catch already cleaned up (this attempt failed, feedback needed),
				// or the user / an external source disconnected mid-flight (which
				// stamps a fresh disconnect time). Only report the error when the
				// disconnect stamp predates this attempt, so a freshly shown
				// Disconnected state is never overwritten by a stale error.
				auto lastDisc = g_lastDisconnectTime.find(deviceId);
				if (lastDisc == g_lastDisconnectTime.end() || lastDisc->second < attemptStart)
				{
					reportError = true;
				}
			}
			// it exists but is not this connection (user disconnected and
			// reconnected): stale failure, skip silently.
		}
		if (connectionToClose)
		{
			try { connectionToClose.Close(); } catch (...) { LOG_CAUGHT_EXCEPTION(); }
		}
		if (reportError)
		{
			// Marshal UI operation to main thread via PostMessage (coroutine may run on WinRT thread-pool)
			auto p = new UiStatusUpdate{ device, errorMessage, DevicePickerDisplayStatusOptions::ShowRetryButton };
			if (!PostMessageW(g_hWnd, WM_UI_UPDATE, reinterpret_cast<WPARAM>(p), 0))
			{
				delete p;
			}
		}
	}
}

winrt::fire_and_forget ConnectDevice(DevicePicker picker, std::wstring_view deviceId)
{
	UNREFERENCED_PARAMETER(picker);
	if (g_shuttingDown) co_return;
	DeviceInformation device{ nullptr };
	try
	{
		device = co_await DeviceInformation::CreateFromIdAsync(deviceId);
	}
	catch (winrt::hresult_error const&)
	{
		// Device lookup failed (e.g. removed/disabled); surface a retryable
		// error instead of letting the exception escape the coroutine.
		LOG_CAUGHT_EXCEPTION();
		auto p = new UiStatusUpdate{ device, _(L"Device not available"), DevicePickerDisplayStatusOptions::ShowRetryButton };
		if (!PostMessageW(g_hWnd, WM_UI_UPDATE, reinterpret_cast<WPARAM>(p), 0))
		{
			delete p;
		}
		co_return;
	}
	if (device.Name().empty())
	{
		// Marshal UI operation to main thread via PostMessage (coroutine may run on WinRT thread-pool)
		auto p = new UiStatusUpdate{ device, _(L"Device not available"), DevicePickerDisplayStatusOptions::ShowRetryButton };
		if (!PostMessageW(g_hWnd, WM_UI_UPDATE, reinterpret_cast<WPARAM>(p), 0))
		{
			delete p;
		}
		co_return;
	}
	ConnectDevice(picker, device);
}

winrt::fire_and_forget ReconnectDeviceTask(std::wstring deviceId)
{
	if (g_shuttingDown) co_return;
	// Delay to allow audio subsystem to release resources before allowing reconnect
	co_await winrt::resume_after(tunables::ReconnectOpenDelay());

	DeviceInformation device{ nullptr };
	try
	{
		device = co_await DeviceInformation::CreateFromIdAsync(deviceId);
	}
	catch (winrt::hresult_error const&)
	{
		// Device no longer exists; silently skip this reconnect attempt.
		LOG_CAUGHT_EXCEPTION();
		co_return;
	}
	if (!device.Name().empty())
	{
		ConnectDevice(g_devicePicker, device);
	}
}

void SetupDevicePicker()
{
	g_devicePicker = DevicePicker();
	winrt::check_hresult(g_devicePicker.as<IInitializeWithWindow>()->Initialize(g_hWnd));

	g_devicePicker.Filter().SupportedDeviceSelectors().Append(AudioPlaybackConnection::GetDeviceSelector());
	g_devicePicker.DevicePickerDismissed([](const auto&, const auto&) {
		SetWindowPos(g_hWnd, nullptr, 0, 0, 0, 0, SWP_NOZORDER | SWP_HIDEWINDOW);
	});
	g_devicePicker.DeviceSelected([](const auto& sender, const auto& args) {
		ConnectDevice(sender, args.SelectedDevice());
	});
	g_devicePicker.DisconnectButtonClicked([](const auto& sender, const auto& args) {
		auto device = args.Device();
		auto deviceIdStr = std::wstring(device.Id());
		AudioPlaybackConnection connectionToClose = nullptr;
		{
			std::lock_guard lock(g_connMutex);
			g_pendingConnections.erase(deviceIdStr);
			auto it = g_audioPlaybackConnections.find(deviceIdStr);
			if (it != g_audioPlaybackConnections.end())
			{
				connectionToClose = it->second.second;
				g_audioPlaybackConnections.erase(it);
				// Stamp the disconnect time so an immediate user-driven
				// reconnect on the same device waits for the A2DP route to
				// release. Without this, the next OpenAsync may complete on
				// a stale endpoint that reports Opened but produces no audio.
				StampDisconnectTime(deviceIdStr);
			}
		}
		if (connectionToClose)
		{
			// Close() off the UI thread: a hung Bluetooth stack must not
			// freeze the picker. The coroutine touches no globals.
			// The connection MUST be passed as a by-value parameter, not
			// captured: a capturing lambda invoked as a temporary is destroyed
			// at the end of this expression, while the coroutine outlives it
			// past the first suspension. Parameters are copied into the
			// coroutine frame and stay valid; captures would dangle.
			[](AudioPlaybackConnection conn) -> winrt::fire_and_forget {
				co_await winrt::resume_background();
				try { conn.Close(); } catch (...) { LOG_CAUGHT_EXCEPTION(); }
			}(std::move(connectionToClose));
		}
		sender.SetDisplayStatus(device, {}, DevicePickerDisplayStatusOptions::None);
	});
}

void SetupSvgIcon()
{
	auto hRes = FindResourceW(g_hInst, MAKEINTRESOURCEW(1), L"SVG");
	FAIL_FAST_LAST_ERROR_IF_NULL(hRes);

	auto size = SizeofResource(g_hInst, hRes);
	FAIL_FAST_LAST_ERROR_IF(size == 0);

	auto hResData = LoadResource(g_hInst, hRes);
	FAIL_FAST_LAST_ERROR_IF_NULL(hResData);

	auto svgData = reinterpret_cast<const char*>(LockResource(hResData));
	FAIL_FAST_IF_NULL_ALLOC(svgData);

	const std::string_view svg(svgData, size);
	const int width = GetSystemMetrics(SM_CXSMICON), height = GetSystemMetrics(SM_CYSMICON);

	g_hIconLight = SvgTohIcon(svg, width, height, { 0, 0, 0, 1 });
	g_hIconDark = SvgTohIcon(svg, width, height, { 1, 1, 1, 1 });
}

void UpdateNotifyIcon()
{
	DWORD value = 0, cbValue = sizeof(value);
	LOG_IF_WIN32_ERROR(RegGetValueW(HKEY_CURRENT_USER, LR"(Software\Microsoft\Windows\CurrentVersion\Themes\Personalize)", L"SystemUsesLightTheme", RRF_RT_REG_DWORD, nullptr, &value, &cbValue));
	g_nid.hIcon = value != 0 ? g_hIconLight : g_hIconDark;

	if (!Shell_NotifyIconW(NIM_MODIFY, &g_nid))
	{
		if (Shell_NotifyIconW(NIM_ADD, &g_nid))
		{
			FAIL_FAST_IF_WIN32_BOOL_FALSE(Shell_NotifyIconW(NIM_SETVERSION, &g_nid));
		}
		else
		{
			LOG_LAST_ERROR();
		}
	}
}
