#include "loader.h"
#include "resource.h"

#include <TlHelp32.h>
#include <winreg.h>
#include <cstring>
#include <cstdio>
#include <cwchar>

#pragma comment(lib, "advapi32.lib")

namespace loader
{

namespace
{

// Generic remote call stub (x86, works for __stdcall and __cdecl targets):
//   void __stdcall stub(call_packet_t* p)
//   { p->function(p->arg1, p->arg2, p->arg3); }
//
//   mov eax, [esp+4]        ; packet
//   push ebp                ; save ebp
//   mov ebp, esp            ; ebp = frame base
//   mov ecx, [eax]          ; function
//   push dword ptr [eax+0Ch]; arg3
//   push dword ptr [eax+8]  ; arg2
//   push dword ptr [eax+4]  ; arg1
//   call ecx
//   mov esp, ebp            ; restore esp (callee popped only its own args)
//   pop ebp
//   ret 4
//
// The callee may pop 0..3 arguments (stdcall) or none (cdecl); restoring ESP
// from EBP makes the stub correct for every case instead of assuming 3.
const unsigned char kCallStub[] = {
	0x8B, 0x44, 0x24, 0x04,   // mov eax,[esp+4]
	0x55,                     // push ebp
	0x89, 0xE5,               // mov ebp,esp
	0x56,                     // push esi
	0x8B, 0xF0,               // mov esi,eax          ; packet
	0x8B, 0x0E,               // mov ecx,[esi]        ; function
	0xFF, 0x76, 0x1C,         // push [esi+1Ch]       ; arg4
	0xFF, 0x76, 0x0C,         // push [esi+0Ch]       ; arg3
	0xFF, 0x76, 0x08,         // push [esi+8]         ; arg2
	0xFF, 0x76, 0x04,         // push [esi+4]         ; arg1
	0xFF, 0xD1,               // call ecx
	0x89, 0x46, 0x10,         // mov [esi+10h],eax    ; result
	0x8B, 0x4E, 0x14,         // mov ecx,[esi+14h]    ; GetLastError
	0x85, 0xC9,               // test ecx,ecx
	0x74, 0x05,               // jz +5
	0xFF, 0xD1,               // call ecx
	0x89, 0x46, 0x18,         // mov [esi+18h],eax    ; last_error
	0x5E,                     // pop esi
	0x89, 0xEC,               // mov esp,ebp
	0x5D,                     // pop ebp
	0xC2, 0x04, 0x00          // ret 4
};

struct call_packet_t
{
	std::uint32_t function;
	std::uint32_t arg1;
	std::uint32_t arg2;
	std::uint32_t arg3;
	std::uint32_t result;
	std::uint32_t get_last_error;
	std::uint32_t last_error;
	std::uint32_t arg4;
};

struct remote_ctx_t
{
	HANDLE process = nullptr;
	std::uint32_t stub = 0;
	std::uint32_t packet = 0;
	std::uint32_t scratch = 0;
	std::uint32_t get_last_error = 0;
};

bool remote_call(remote_ctx_t& ctx, std::uint32_t function,
	std::uint32_t arg1, std::uint32_t arg2, std::uint32_t arg3,
	std::uint32_t* result, std::uint32_t* last_error = nullptr,
	std::uint32_t arg4 = 0)
{
	if (result)
		*result = 0;
	if (last_error)
		*last_error = 0;

	call_packet_t packet = { function, arg1, arg2, arg3, 0, ctx.get_last_error, 0, arg4 };
	if (!WriteProcessMemory(ctx.process, reinterpret_cast<void*>(static_cast<std::uintptr_t>(ctx.packet)), &packet, sizeof(packet), nullptr))
		return false;

	HANDLE thread = CreateRemoteThread(ctx.process, nullptr, 0,
		reinterpret_cast<LPTHREAD_START_ROUTINE>(static_cast<std::uintptr_t>(ctx.stub)),
		reinterpret_cast<void*>(static_cast<std::uintptr_t>(ctx.packet)), 0, nullptr);
	if (!thread)
		return false;

	WaitForSingleObject(thread, 30000);

	DWORD exit_code = 0;
	GetExitCodeThread(thread, &exit_code);
	CloseHandle(thread);

	call_packet_t out = {};
	if (ReadProcessMemory(ctx.process, reinterpret_cast<void*>(static_cast<std::uintptr_t>(ctx.packet)), &out, sizeof(out), nullptr))
	{
		if (result)
			*result = out.result;
		if (last_error)
			*last_error = out.last_error;
	}
	else if (result)
	{
		*result = static_cast<std::uint32_t>(exit_code);
	}
	return true;
}

// Copy a NUL terminated string into the remote scratch buffer and return its address.
std::uint32_t push_scratch(remote_ctx_t& ctx, const char* text)
{
	const std::size_t length = std::strlen(text) + 1;
	if (length > 0x800)
		return 0;
	if (!WriteProcessMemory(ctx.process, reinterpret_cast<void*>(static_cast<std::uintptr_t>(ctx.scratch)), text, length, nullptr))
		return 0;
	return ctx.scratch;
}

std::uint32_t remote_module_base(DWORD pid, const char* module_name)
{
	HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
	if (snapshot == INVALID_HANDLE_VALUE)
		return 0;

	MODULEENTRY32W entry = {};
	entry.dwSize = sizeof(entry);

	std::uint32_t base = 0;
	if (Module32FirstW(snapshot, &entry))
	{
		do
		{
			char name[MAX_MODULE_NAME32 + 1] = {};
			WideCharToMultiByte(CP_ACP, 0, entry.szModule, -1, name, MAX_MODULE_NAME32, nullptr, nullptr);
			if (_stricmp(name, module_name) == 0)
			{
				base = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(entry.modBaseAddr));
				break;
			}
		} while (Module32NextW(snapshot, &entry));
	}

	CloseHandle(snapshot);
	return base;
}

// 刚启动的进程可能还没把模块表建好(Toolhelp 拿不到), 等待模块就绪
bool wait_for_process_modules(DWORD pid, int timeout_ms)
{
	const ULONGLONG deadline = GetTickCount64() + (ULONGLONG)timeout_ms;
	do
	{
		if (remote_module_base(pid, "kernel32.dll") != 0)
			return true;
		Sleep(150);
	} while (GetTickCount64() < deadline);
	return false;
}

// Resolve an export address the way it appears inside the target process.
// Works across forwarders (e.g. api-ms-win-crt-* -> ucrtbase) by locating the
// module that actually owns the address and adding the same offset to the
// target's base of that module.
std::uint32_t remote_export(DWORD pid, const char* dll, const char* function)
{
	HMODULE local = LoadLibraryA(dll);
	if (!local)
		return 0;

	FARPROC address = GetProcAddress(local, function);
	if (!address)
		return 0;

	HMODULE owner = nullptr;
	if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
		reinterpret_cast<LPCSTR>(address), &owner) || !owner)
		return 0;

	char owner_path[MAX_PATH] = {};
	if (!GetModuleFileNameA(owner, owner_path, MAX_PATH))
		return 0;

	const char* owner_name = std::strrchr(owner_path, '\\');
	owner_name = owner_name ? owner_name + 1 : owner_path;

	std::uint32_t remote_owner = remote_module_base(pid, owner_name);
	for (int attempt = 0; attempt < 10 && !remote_owner; ++attempt)
	{
		Sleep(100);
		remote_owner = remote_module_base(pid, owner_name);
	}
	if (!remote_owner)
		return 0;

	const std::uint32_t local_offset = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(address))
		- static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(owner));
	return remote_owner + local_offset;
}

void apply_relocations(std::vector<std::uint8_t>& image, std::uint32_t delta)
{
	if (!delta)
		return;

	auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(image.data());
	auto* nt = reinterpret_cast<IMAGE_NT_HEADERS32*>(image.data() + dos->e_lfanew);
	const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC];
	if (!dir.VirtualAddress || !dir.Size)
		return;

	std::size_t offset = 0;
	while (offset + sizeof(IMAGE_BASE_RELOCATION) <= dir.Size)
	{
		auto* block = reinterpret_cast<IMAGE_BASE_RELOCATION*>(image.data() + dir.VirtualAddress + offset);
		if (!block->SizeOfBlock)
			break;

		const std::size_t count = (block->SizeOfBlock - sizeof(IMAGE_BASE_RELOCATION)) / sizeof(std::uint16_t);
		auto* entries = reinterpret_cast<std::uint16_t*>(reinterpret_cast<std::uint8_t*>(block) + sizeof(IMAGE_BASE_RELOCATION));

		for (std::size_t i = 0; i < count; ++i)
		{
			const std::uint16_t type = static_cast<std::uint16_t>(entries[i] >> 12);
			const std::uint16_t page_offset = static_cast<std::uint16_t>(entries[i] & 0x0FFF);
			if (type != IMAGE_REL_BASED_HIGHLOW)
				continue;

			auto* patch = reinterpret_cast<std::uint32_t*>(image.data() + block->VirtualAddress + page_offset);
			*patch += delta;
		}

		offset += block->SizeOfBlock;
	}
}

} // namespace

// 删除上次注入遗留的临时 DLL(游戏退出后文件才会解锁)
void cleanup_stale_temp_dlls()
{
	// 注入会把 DLL 临时放进 %SystemRoot%\\Temp 和 %TEMP%, 这里把上次留下的清掉。
	std::wstring directories[2];
	int count = 0;

	wchar_t windows_directory[MAX_PATH] = {};
	if (GetWindowsDirectoryW(windows_directory, MAX_PATH))
		directories[count++] = std::wstring(windows_directory) + L"\\Temp\\";

	wchar_t temp_directory[MAX_PATH] = {};
	if (GetTempPathW(MAX_PATH, temp_directory))
		directories[count++] = temp_directory;

	for (int i = 0; i < count; ++i)
	{
		const std::wstring pattern = directories[i] + L"gs_*.dll";
		WIN32_FIND_DATAW data = {};
		HANDLE find = FindFirstFileW(pattern.c_str(), &data);
		if (find == INVALID_HANDLE_VALUE)
			continue;

		do
		{
			if (!(data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
			{
				const std::wstring file = directories[i] + data.cFileName;
				DeleteFileW(file.c_str());
			}
		} while (FindNextFileW(find, &data));

		FindClose(find);
	}
}

DWORD find_csgo_pid()
{
	DWORD pid = 0;

	HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	if (snapshot == INVALID_HANDLE_VALUE)
		return 0;

	PROCESSENTRY32W process = {};
	process.dwSize = sizeof(process);

	if (Process32FirstW(snapshot, &process))
	{
		do
		{
			if (_wcsicmp(process.szExeFile, L"csgo.exe") == 0)
			{
				pid = process.th32ProcessID;
				break;
			}
		} while (Process32NextW(snapshot, &process));
	}

	CloseHandle(snapshot);
	return pid;
}


bool module_present(DWORD pid, const char* module_name)
{
	return remote_module_base(pid, module_name) != 0;
}

bool cheat_image_stats(DWORD pid, std::uint64_t* nonzero_bytes)
{
	if (nonzero_bytes)
		*nonzero_bytes = 0;

	HANDLE process = OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_INFORMATION, FALSE, pid);
	if (!process)
		return false;

	const std::size_t size = 0x2FC000;
	std::vector<std::uint8_t> buffer(size, 0);
	SIZE_T read = 0;
	const bool ok = ReadProcessMemory(process,
		reinterpret_cast<LPCVOID>(static_cast<std::uintptr_t>(0x43310000)),
		buffer.data(), size, &read) != FALSE;
	CloseHandle(process);

	if (read)
	{
		std::uint64_t nonzero = 0;
		for (std::size_t i = 0; i < read; ++i)
			if (buffer[i])
				++nonzero;
		if (nonzero_bytes)
			*nonzero_bytes = nonzero;
	}

	return ok;
}


namespace
{
std::vector<std::uint8_t> load_rcdata(int id)
{
	std::vector<std::uint8_t> data;

	HMODULE self = GetModuleHandleW(nullptr);
	HRSRC resource = FindResourceW(self, MAKEINTRESOURCEW(id), RT_RCDATA);
	if (!resource)
		return data;

	HGLOBAL loaded = LoadResource(self, resource);
	if (!loaded)
		return data;

	const void* pointer = LockResource(loaded);
	const DWORD size = SizeofResource(self, resource);
	if (!pointer || !size)
		return data;

	const auto* bytes = static_cast<const std::uint8_t*>(pointer);
	data.assign(bytes, bytes + size);
	return data;
}
} // namespace


std::vector<std::uint8_t> embedded_dll()
{
	return load_rcdata(IDR_SKEETDLL);
}


std::vector<std::uint8_t> embedded_tr_dll()
{
	return load_rcdata(IDR_SKEETTR);
}


std::vector<std::uint8_t> embedded_tr_map()
{
	return load_rcdata(IDR_TRMAP);
}

static std::wstring steam_exe_path()
{
	wchar_t value[MAX_PATH * 2] = {};
	DWORD size = sizeof(value);
	if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamExe",
		RRF_RT_REG_SZ, nullptr, value, &size) == ERROR_SUCCESS && value[0])
		return value;

	const wchar_t* candidates[] = {
		L"C:\\Program Files (x86)\\Steam\\steam.exe",
		L"C:\\Program Files\\Steam\\steam.exe",
		L"D:\\Steam\\steam.exe",
		L"E:\\Steam\\steam.exe",
		L"F:\\Steam\\steam.exe"
	};
	for (const wchar_t* candidate : candidates)
		if (GetFileAttributesW(candidate) != INVALID_FILE_ATTRIBUTES)
			return candidate;

	return std::wstring();
}

namespace
{
bool file_exists_w(const std::wstring& path)
{
	return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

std::wstring steam_install_path()
{
	wchar_t value[MAX_PATH * 2] = {};
	DWORD size = sizeof(value);

	if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath",
		RRF_RT_REG_SZ, nullptr, value, &size) == ERROR_SUCCESS && value[0])
		return value;

	size = sizeof(value);
	if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Valve\\Steam", L"InstallPath",
		RRF_RT_REG_SZ, nullptr, value, &size) == ERROR_SUCCESS && value[0])
		return value;

	size = sizeof(value);
	if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Valve\\Steam", L"InstallPath",
		RRF_RT_REG_SZ, nullptr, value, &size) == ERROR_SUCCESS && value[0])
		return value;

	return std::wstring();
}

// Parse steamapps\libraryfolders.vdf and append every library root.
// Old format:  "1"    "D:\\SteamLibrary"
// New format:  "path" "D:\\SteamLibrary"
void add_library_paths_from_vdf(const std::wstring& vdf_path, std::vector<std::wstring>& libraries)
{
	HANDLE file = CreateFileW(vdf_path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
		nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE)
		return;

	LARGE_INTEGER file_size = {};
	if (!GetFileSizeEx(file, &file_size) || file_size.QuadPart <= 0 || file_size.QuadPart > (1 << 20))
	{
		CloseHandle(file);
		return;
	}

	std::string data(static_cast<std::size_t>(file_size.QuadPart), '\0');
	DWORD read = 0;
	ReadFile(file, &data[0], static_cast<DWORD>(data.size()), &read, nullptr);
	CloseHandle(file);
	data.resize(read);

	std::size_t position = 0;
	while (position < data.size())
	{
		std::size_t line_end = data.find('\n', position);
		if (line_end == std::string::npos)
			line_end = data.size();
		const std::string line = data.substr(position, line_end - position);
		position = line_end + 1;

		const std::size_t q1 = line.find('"');
		if (q1 == std::string::npos) continue;
		const std::size_t q2 = line.find('"', q1 + 1);
		if (q2 == std::string::npos) continue;
		const std::string key = line.substr(q1 + 1, q2 - q1 - 1);

		const std::size_t q3 = line.find('"', q2 + 1);
		if (q3 == std::string::npos) continue;
		const std::size_t q4 = line.find('"', q3 + 1);
		if (q4 == std::string::npos) continue;
		const std::string value = line.substr(q3 + 1, q4 - q3 - 1);

		const bool is_path_key = (key == "path");
		const bool is_numeric_key = !key.empty() && key.find_first_not_of("0123456789") == std::string::npos;
		if (!is_path_key && !is_numeric_key)
			continue;

		std::string unescaped;
		unescaped.reserve(value.size());
		for (std::size_t i = 0; i < value.size(); ++i)
		{
			if (value[i] == '\\' && i + 1 < value.size() && value[i + 1] == '\\')
			{
				unescaped += '\\';
				++i;
			}
			else
			{
				unescaped += value[i];
			}
		}

		wchar_t wide[MAX_PATH * 2] = {};
		if (!unescaped.empty() &&
			MultiByteToWideChar(CP_UTF8, 0, unescaped.c_str(), -1, wide, _countof(wide)) > 0)
			libraries.push_back(wide);
	}
}
} // namespace

std::wstring find_csgo_exe()
{
	std::vector<std::wstring> libraries;

	const std::wstring steam = steam_install_path();
	if (!steam.empty())
	{
		libraries.push_back(steam);
		add_library_paths_from_vdf(steam + L"\\steamapps\\libraryfolders.vdf", libraries);
	}

	for (const std::wstring& library : libraries)
	{
		const std::wstring candidate = library + L"\\steamapps\\common\\Counter-Strike Global Offensive\\csgo.exe";
		if (file_exists_w(candidate))
			return candidate;
	}

	// Already running: take the real process path.
	const DWORD pid = find_csgo_pid();
	if (pid)
	{
		HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
		if (process)
		{
			wchar_t path[MAX_PATH * 2] = {};
			DWORD length = _countof(path);
			const bool ok = QueryFullProcessImageNameW(process, 0, path, &length) && length != 0;
			CloseHandle(process);
			if (ok)
				return path;
		}
	}

	// Last resort: common install locations.
	const wchar_t* fallbacks[] = {
		L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\Counter-Strike Global Offensive\\csgo.exe",
		L"C:\\Program Files\\Steam\\steamapps\\common\\Counter-Strike Global Offensive\\csgo.exe",
		L"D:\\SteamLibrary\\steamapps\\common\\Counter-Strike Global Offensive\\csgo.exe",
		L"E:\\SteamLibrary\\steamapps\\common\\Counter-Strike Global Offensive\\csgo.exe",
		L"F:\\SteamLibrary\\steamapps\\common\\Counter-Strike Global Offensive\\csgo.exe"
	};
	for (const wchar_t* fallback : fallbacks)
		if (GetFileAttributesW(fallback) != INVALID_FILE_ATTRIBUTES)
			return fallback;

	return std::wstring();
}

std::string launch_csgo()
{
	// 直接启动本地的 csgo.exe, 而不是走 Steam(730 现在会被识别为 CS2)
	const std::wstring exe = find_csgo_exe();
	if (exe.empty())
		return "csgo.exe not found";

	const std::size_t slash = exe.find_last_of(L'\\');
	const std::wstring working_directory = slash == std::wstring::npos ? std::wstring() : exe.substr(0, slash);

	std::wstring command = L"\"" + exe + L"\" -insecure";
	std::vector<wchar_t> buffer(command.begin(), command.end());
	buffer.push_back(0);

	STARTUPINFOW startup = {};
	startup.cb = sizeof(startup);
	PROCESS_INFORMATION process = {};
	if (!CreateProcessW(exe.c_str(), buffer.data(), nullptr, nullptr, FALSE, 0, nullptr,
		working_directory.empty() ? nullptr : working_directory.c_str(), &startup, &process))
		return "failed to start csgo.exe";

	CloseHandle(process.hThread);
	CloseHandle(process.hProcess);
	return std::string();
}

bool wait_for_game_ready(DWORD pid, int timeout_ms)
{
	const ULONGLONG deadline = GetTickCount64() + (ULONGLONG)timeout_ms;
	while (GetTickCount64() < deadline)
	{
		// 进程已退出则不再等待
		HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, pid);
		if (process)
		{
			const bool exited = WaitForSingleObject(process, 0) == WAIT_OBJECT_0;
			CloseHandle(process);
			if (exited)
				return false;
		}

		HWND window = FindWindowW(L"Valve001", nullptr);
		if (window)
		{
			DWORD window_pid = 0;
			GetWindowThreadProcessId(window, &window_pid);
			if (window_pid == pid && IsWindowVisible(window))
				return true;
		}

		Sleep(300);
	}

	return false;
}

std::string reserve_cheat_base(DWORD pid)
{
	HANDLE process = nullptr;
	for (int attempt = 0; attempt < 40 && !process; ++attempt)
	{
		process = OpenProcess(PROCESS_VM_OPERATION | PROCESS_QUERY_INFORMATION, FALSE, pid);
		if (!process)
			Sleep(100);
	}
	if (!process)
		return "OpenProcess failed";

	std::string result;
	LPVOID reserved = VirtualAllocEx(process, reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x43310000)), 0x2FC000,
		MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
	if (!reserved)
	{
		bool already_injected = false;
		MEMORY_BASIC_INFORMATION info = {};
		if (VirtualQueryEx(process, reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x43310000)), &info, sizeof(info)))
			already_injected = (info.State == MEM_COMMIT && info.Protect == PAGE_EXECUTE_READWRITE && info.RegionSize >= 0x2FC000);

		result = already_injected
			? "CSGO already injected - close the game and start again"
			: "0x43310000 is in use - close CSGO and start again";
	}

	CloseHandle(process);
	return result;
}


void release_cheat_base(DWORD pid)
{
	HANDLE process = OpenProcess(PROCESS_VM_OPERATION, FALSE, pid);
	if (!process)
		return;
	VirtualFreeEx(process, reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x43310000)), 0, MEM_RELEASE);
	CloseHandle(process);
}


// ---------------------------------------------------------------- 手动映射辅助
typedef LONG(NTAPI* nt_query_information_process_t)(HANDLE, ULONG, PVOID, ULONG, PULONG);
typedef LONG(NTAPI* nt_query_information_thread_t)(HANDLE, ULONG, PVOID, ULONG, PULONG);

// 临时诊断: 手动映射的 PEB 登记过程写到 %TEMP%\\manual_map.log
static void mm_log(const char* format, ...)
{
	if (GetEnvironmentVariableA("GS_MMLOG", nullptr, 0) == 0)
		return;

	wchar_t dir[MAX_PATH] = {};
	if (!GetTempPathW(MAX_PATH, dir))
		return;
	const std::wstring file = std::wstring(dir) + L"manual_map.log";
	HANDLE handle = CreateFileW(file.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr,
		OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (handle == INVALID_HANDLE_VALUE)
		return;

	char text[512] = {};
	va_list args;
	va_start(args, format);
	_vsnprintf_s(text, _countof(text), _TRUNCATE, format, args);
	va_end(args);

	SYSTEMTIME now = {};
	GetLocalTime(&now);
	char line[640] = {};
	_snprintf_s(line, _countof(line), _TRUNCATE, "[%02d:%02d:%02d] %s\r\n",
		now.wHour, now.wMinute, now.wSecond, text);
	DWORD written = 0;
	WriteFile(handle, line, (DWORD)std::strlen(line), &written, nullptr);
	CloseHandle(handle);
}

static std::uint32_t read_remote_u32(HANDLE process, std::uint32_t address, bool* ok = nullptr)
{
	std::uint32_t value = 0;
	const bool read = ReadProcessMemory(process, reinterpret_cast<void*>(static_cast<std::uintptr_t>(address)),
		&value, sizeof(value), nullptr) != FALSE;
	if (ok)
		*ok = read;
	return value;
}

// NtQueryInformationProcess 在这台机器上被拦截(固定返回 C0000004), 改用一段远程代码
// 直接读 fs:[0x30] 拿 PEB —— 每个线程的 fs 指向同一个进程 PEB。
static std::uint32_t target_peb(remote_ctx_t& ctx)
{
	const std::uint32_t stub = ctx.stub + 0x1300;
	const unsigned char code[] = {
		0x64, 0xA1, 0x30, 0x00, 0x00, 0x00,   // mov eax, dword ptr fs:[0x30]
		0xC3                                  // ret
	};
	if (!WriteProcessMemory(ctx.process, reinterpret_cast<void*>(static_cast<std::uintptr_t>(stub)),
		code, sizeof(code), nullptr))
		return 0;

	std::uint32_t peb = 0;
	if (!remote_call(ctx, stub, 0, 0, 0, &peb))
		return 0;
	return peb;
}

// 把镜像登记进 PEB 的模块链表: SafeSEH 校验、GetModuleHandle、新线程的 TLS 分配
// 都依赖这份链表。没有这一步, 模块内的异常处理器会被判成 0xC00001A5。
static bool register_module_in_peb(remote_ctx_t& ctx, std::uint32_t image_base, std::uint32_t image_size,
	std::uint32_t entry_point, std::uint16_t tls_index, const wchar_t* module_name)
{
	HANDLE process = ctx.process;
	const std::uint32_t peb = target_peb(ctx);
	mm_log("peb=%08X", (unsigned)peb);
	if (!peb)
		return false;

	bool ok = false;
	const std::uint32_t ldr = read_remote_u32(process, peb + 0x0C, &ok);
	mm_log("ldr=%08X ok=%d", (unsigned)ldr, ok ? 1 : 0);
	if (!ok || !ldr)
		return false;

	const std::uint32_t in_load_order = ldr + 0x0C;
	const std::uint32_t in_memory_order = ldr + 0x14;
	const std::uint32_t in_init_order = ldr + 0x1C;
	mm_log("heads=%08X/%08X/%08X", (unsigned)in_load_order, (unsigned)in_memory_order, (unsigned)in_init_order);

	const std::size_t name_length = std::wcslen(module_name);
	const std::size_t name_bytes = (name_length + 1) * sizeof(wchar_t);
	const std::size_t block_size = 0x100 + name_bytes;

	void* block = VirtualAllocEx(process, nullptr, block_size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
	if (!block)
		return false;

	const std::uint32_t entry = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(block));
	const std::uint32_t name_buffer = entry + 0x100;

	unsigned char entry_bytes[0x100] = {};
	std::memcpy(entry_bytes + 0x18, &image_base, 4);
	std::memcpy(entry_bytes + 0x1C, &entry_point, 4);
	std::memcpy(entry_bytes + 0x20, &image_size, 4);

	struct unicode_string_t
	{
		std::uint16_t length;
		std::uint16_t maximum;
		std::uint32_t buffer;
	} full_name = {}, base_name = {};
	full_name.length = static_cast<std::uint16_t>(name_length * sizeof(wchar_t));
	full_name.maximum = static_cast<std::uint16_t>(name_bytes);
	full_name.buffer = name_buffer;
	base_name = full_name;

	std::memcpy(entry_bytes + 0x24, &full_name, sizeof(full_name));
	std::memcpy(entry_bytes + 0x2C, &base_name, sizeof(base_name));

	const std::uint32_t flags = 0x00000000;  // 允许加载器为该模块做每线程 TLS/DllMain
	std::memcpy(entry_bytes + 0x34, &flags, 4);
	const std::uint16_t load_count = 1;
	std::memcpy(entry_bytes + 0x38, &load_count, 2);
	std::memcpy(entry_bytes + 0x3A, &tls_index, 2);

	// LdrpInitializeThread 会解引用 entry->DdagNode(0x50) 并读 DdagNode->State(0x20),
	// 与 LdrModulesReadyToRun(9) 比较; 伪造项必须给一个合法的 DDAG 节点。
	void* ddag_memory = VirtualAllocEx(process, nullptr, 0x100, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
	if (!ddag_memory)
		return false;
	const std::uint32_t ddag = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(ddag_memory));
	const std::uint32_t node_link = entry + 0x54;

	unsigned char node[0x40] = {};
	std::memcpy(node + 0x00, &node_link, 4);          // Modules.Flink -> entry->NodeModuleLink
	std::memcpy(node + 0x04, &node_link, 4);          // Modules.Blink
	const std::uint32_t node_load_count = 1;
	std::memcpy(node + 0x0C, &node_load_count, 4);
	const std::uint32_t node_state = 9;               // LdrModulesReadyToRun
	std::memcpy(node + 0x20, &node_state, 4);
	if (!WriteProcessMemory(process, ddag_memory, node, sizeof(node), nullptr))
		return false;

	// entry->DdagNode / NodeModuleLink (链表指向 DDAG 的头)
	std::memcpy(entry_bytes + 0x50, &ddag, 4);
	std::memcpy(entry_bytes + 0x54, &ddag, 4);
	std::memcpy(entry_bytes + 0x58, &ddag, 4);

	if (!WriteProcessMemory(process, block, entry_bytes, sizeof(entry_bytes), nullptr))
		return false;
	if (!WriteProcessMemory(process, reinterpret_cast<void*>(static_cast<std::uintptr_t>(name_buffer)),
		module_name, name_bytes, nullptr))
		return false;

	auto link = [&](std::uint32_t head, std::uint32_t links) -> bool
	{
		bool read_ok = false;
		const std::uint32_t previous = read_remote_u32(process, head + 4, &read_ok);
		if (!read_ok || !previous)
			return false;

		const std::uint32_t pair[2] = { head, previous };
		if (!WriteProcessMemory(process, reinterpret_cast<void*>(static_cast<std::uintptr_t>(links)),
			pair, sizeof(pair), nullptr))
			return false;
		if (!WriteProcessMemory(process, reinterpret_cast<void*>(static_cast<std::uintptr_t>(previous)),
			&links, sizeof(links), nullptr))
			return false;
		if (!WriteProcessMemory(process, reinterpret_cast<void*>(static_cast<std::uintptr_t>(head + 4)),
			&links, sizeof(links), nullptr))
			return false;
		return true;
	};

	const bool load_ok = link(in_load_order, entry + 0x00);
	// 线程 TLS 分配走 InMemoryOrder, 必须一起插, 否则新线程拿不到本模块的 TLS 块。
	const bool memory_ok = link(in_memory_order, entry + 0x08);
	// InInitializationOrder 先不插(初始化顺序列表被内核用于已加载模块, 风险更高)。
	const bool init_ok = true;
	(void)in_init_order;
	mm_log("link=%d/%d/%d entry=%08X", load_ok ? 1 : 0, memory_ok ? 1 : 0, init_ok ? 1 : 0, (unsigned)entry);

	// 插入加载器的哈希表(LdrpHashTable 的某个桶): 只进 InLoadOrder 而哈希链是空的,
	// 内核在创建线程遍历模块时会在 ntdll 数据区踩空。
	{
		bool ok_head = false;
		const std::uint32_t first = read_remote_u32(process, in_load_order, &ok_head);
		if (ok_head && first && first != in_load_order)
		{
			bool ok_links = false;
			const std::uint32_t hash_flink = read_remote_u32(process, first + 0x3C, &ok_links);
			const std::uint32_t hash_blink = read_remote_u32(process, first + 0x40, &ok_links);
			if (ok_links && hash_flink && hash_blink)
			{
				const std::uint32_t hash_links = entry + 0x3C;
				const std::uint32_t pair[2] = { hash_flink, hash_blink };
				WriteProcessMemory(process, reinterpret_cast<void*>(static_cast<std::uintptr_t>(hash_links)),
					pair, sizeof(pair), nullptr);
				WriteProcessMemory(process, reinterpret_cast<void*>(static_cast<std::uintptr_t>(hash_blink)),
					&hash_links, sizeof(hash_links), nullptr);
				WriteProcessMemory(process, reinterpret_cast<void*>(static_cast<std::uintptr_t>(hash_flink + 4)),
					&hash_links, sizeof(hash_links), nullptr);
				mm_log("hash inserted links=%08X flink=%08X blink=%08X",
					(unsigned)hash_links, (unsigned)hash_flink, (unsigned)hash_blink);
			}
		}
	}

	// 登记后遍历一遍, 确认我们的模块真的在链表里
	std::uint32_t current = read_remote_u32(process, in_load_order);
	int found_at = -1;
	int total = 0;
	for (int i = 0; i < 400 && current && current != in_load_order; ++i)
	{
		const std::uint32_t base = read_remote_u32(process, current + 0x18);
		if (base == image_base)
			found_at = i;
		++total;
		current = read_remote_u32(process, current);
	}
	mm_log("walk total=%d found_at=%d", total, found_at);

	return load_ok && memory_ok && init_ok;
}

// 为已存在的每个线程分配本模块的 TLS 块(内核只给新线程分配)。
static bool setup_tls_blocks(HANDLE process, DWORD pid, std::uint32_t index,
	std::uint32_t template_rva, std::uint32_t template_size, const std::vector<std::uint8_t>& image)
{
	if (template_size == 0)
		template_size = sizeof(void*);

	// 先把模板复制到目标里的一块内存, 每个线程块都从这里拷。
	void* prototype = VirtualAllocEx(process, nullptr, template_size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
	if (!prototype)
		return false;
	if (template_rva + template_size <= image.size())
		WriteProcessMemory(process, prototype, image.data() + template_rva, template_size, nullptr);

	const std::uint32_t prototype_address = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(prototype));

	const HMODULE ntdll = GetModuleHandleA("ntdll.dll");
	auto query_thread = reinterpret_cast<nt_query_information_thread_t>(
		ntdll ? GetProcAddress(ntdll, "NtQueryInformationThread") : nullptr);
	if (!query_thread)
		return false;

	HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
	if (snapshot == INVALID_HANDLE_VALUE)
		return false;

	THREADENTRY32 thread = {};
	thread.dwSize = sizeof(thread);
	bool any = false;

	if (Thread32First(snapshot, &thread))
	{
		do
		{
			if (thread.th32OwnerProcessID != pid)
				continue;

			HANDLE handle = OpenThread(THREAD_QUERY_INFORMATION, FALSE, thread.th32ThreadID);
			if (!handle)
				continue;

			unsigned char info[64] = {};
			ULONG length = 0;
			std::uint32_t teb = 0;
			if (query_thread(handle, 0, info, sizeof(info), &length) >= 0)
				teb = *reinterpret_cast<std::uint32_t*>(info + 4);
			CloseHandle(handle);

			if (!teb)
				continue;

			bool ok = false;
			const std::uint32_t array = read_remote_u32(process, teb + 0x2C, &ok);  // TEB->ThreadLocalStoragePointer
			if (!ok || !array)
				continue;

			const std::uint32_t slot = array + index * sizeof(std::uint32_t);
			if (read_remote_u32(process, slot) != 0)
				continue;  // 已经有块

			void* block = VirtualAllocEx(process, nullptr, template_size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
			if (!block)
				continue;

			const std::uint32_t block_address = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(block));
			std::vector<std::uint8_t> zeros(template_size, 0);
			WriteProcessMemory(process, block, zeros.data(), template_size, nullptr);
			if (WriteProcessMemory(process, reinterpret_cast<void*>(static_cast<std::uintptr_t>(slot)),
				&block_address, sizeof(block_address), nullptr))
				any = true;
		} while (Thread32Next(snapshot, &thread));
	}

	CloseHandle(snapshot);
	return any;
}

std::string inject_manual_map(DWORD pid, const std::vector<std::uint8_t>& file, const wchar_t* module_name)
{
	if (file.size() < sizeof(IMAGE_DOS_HEADER))
		return "invalid dll image (too small)";

	auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(file.data());
	if (dos->e_magic != IMAGE_DOS_SIGNATURE)
		return "invalid dll image (no MZ)";
	if (dos->e_lfanew <= 0 || static_cast<std::size_t>(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS32) > file.size())
		return "invalid dll image (no PE header)";

	auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(file.data() + dos->e_lfanew);
	if (nt->Signature != IMAGE_NT_SIGNATURE)
		return "invalid dll image (bad signature)";
	if (nt->FileHeader.Machine != IMAGE_FILE_MACHINE_I386)
		return "dll is not 32-bit";

	const std::uint32_t size_of_image = nt->OptionalHeader.SizeOfImage;
	const std::uint32_t size_of_headers = nt->OptionalHeader.SizeOfHeaders;
	const std::uint32_t preferred_base = nt->OptionalHeader.ImageBase;
	const std::uint32_t entry_rva = nt->OptionalHeader.AddressOfEntryPoint;
	if (!size_of_image || size_of_headers > size_of_image)
		return "invalid dll image (bad sizes)";

	HANDLE process = nullptr;
	for (int attempt = 0; attempt < 40 && !process; ++attempt)
	{
		process = OpenProcess(PROCESS_ALL_ACCESS, FALSE, pid);
		if (!process)
			Sleep(100);
	}
	if (!process)
		return "OpenProcess failed";

	// 目标可能刚启动, 等模块表就绪后再解析函数地址
	if (!wait_for_process_modules(pid, 20000))
	{
		CloseHandle(process);
		return "target modules not ready (game still starting?)";
	}

	// 1) reserve the fixed cheat image base used by skeet_t::map()
	LPVOID cheat = VirtualAllocEx(process, reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x43310000)), 0x2FC000,
		MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
	if (!cheat)
		{
			// 可能已由 reserve_cheat_base() 提前预留 -> 视为成功
			bool reserved = false;
			MEMORY_BASIC_INFORMATION info = {};
			if (VirtualQueryEx(process, reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x43310000)), &info, sizeof(info)))
				reserved = (info.State == MEM_COMMIT && info.Protect == PAGE_EXECUTE_READWRITE &&
					info.RegionSize >= 0x2FC000 &&
					info.AllocationBase == reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x43310000)));
	
			if (!reserved)
			{
				const DWORD last = GetLastError();
				CloseHandle(process);
				if (last == ERROR_INVALID_ADDRESS || last == ERROR_ACCESS_DENIED)
					return "0x43310000 is in use - close CSGO and start again";
				return "VirtualAllocEx (cheat base) failed";
			}
		}

	// 2) working area: stub + call packet + scratch (all RWX, remote)
	LPVOID work = VirtualAllocEx(process, nullptr, 0x2000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
	if (!work)
	{
		CloseHandle(process);
		return "VirtualAllocEx (stub) failed";
	}

	remote_ctx_t ctx;
	ctx.process = process;
	ctx.stub = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(work));
	ctx.packet = ctx.stub + 0x100;
	ctx.scratch = ctx.stub + 0x200;

	if (!WriteProcessMemory(process, reinterpret_cast<void*>(static_cast<std::uintptr_t>(ctx.stub)), kCallStub, sizeof(kCallStub), nullptr))
	{
		CloseHandle(process);
		return "WriteProcessMemory (stub) failed";
	}

	const std::uint32_t load_library_a = remote_export(pid, "kernel32.dll", "LoadLibraryA");
	const std::uint32_t get_proc_address = remote_export(pid, "kernel32.dll", "GetProcAddress");
	const std::uint32_t tls_alloc = remote_export(pid, "kernel32.dll", "TlsAlloc");
	if (!load_library_a)
	{
		CloseHandle(process);
		return "failed to resolve LoadLibraryA in target";
	}
	if (!get_proc_address)
	{
		CloseHandle(process);
		return "failed to resolve GetProcAddress in target";
	}

	// 3) allocate the image (preferred base first)
	LPVOID image_remote = VirtualAllocEx(process,
		reinterpret_cast<void*>(static_cast<std::uintptr_t>(preferred_base)),
		size_of_image, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
	if (!image_remote)
		image_remote = VirtualAllocEx(process, nullptr, size_of_image,
			MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
	if (!image_remote)
	{
		CloseHandle(process);
		return "VirtualAllocEx (image) failed";
	}

	const std::uint32_t remote_base = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(image_remote));
	mm_log("image base=%08X preferred=%08X size=%X entry_rva=%X headers=%X",
		(unsigned)remote_base, (unsigned)preferred_base, (unsigned)size_of_image,
		(unsigned)entry_rva, (unsigned)size_of_headers);

	// 4) build the image locally
	std::vector<std::uint8_t> image(size_of_image, 0);
	std::memcpy(image.data(), file.data(), size_of_headers);

	const IMAGE_SECTION_HEADER* sections = IMAGE_FIRST_SECTION(nt);
	for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i)
	{
		const IMAGE_SECTION_HEADER& section = sections[i];
		if (!section.SizeOfRawData || !section.PointerToRawData)
			continue;
		if (static_cast<std::size_t>(section.PointerToRawData) + section.SizeOfRawData > file.size())
			continue;

		std::size_t copy = section.SizeOfRawData;
		if (section.VirtualAddress + copy > size_of_image)
			copy = size_of_image - section.VirtualAddress;
		if (!copy)
			continue;

		std::memcpy(image.data() + section.VirtualAddress, file.data() + section.PointerToRawData, copy);
	}

	if (remote_base != preferred_base)
		apply_relocations(image, remote_base - preferred_base);

	// 5) resolve imports inside the target
	const IMAGE_DATA_DIRECTORY& import_dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
	std::string failure;
	std::size_t resolved = 0;

	if (import_dir.VirtualAddress && import_dir.Size)
	{
		auto* descriptor = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(image.data() + import_dir.VirtualAddress);
		while (descriptor->Name)
		{
			const char* dll_name = reinterpret_cast<const char*>(image.data() + descriptor->Name);

			std::uint32_t module = 0;
			const std::uint32_t name_pointer = push_scratch(ctx, dll_name);
			if (!name_pointer || !remote_call(ctx, load_library_a, name_pointer, 0, 0, &module) || !module || module >= 0xC0000000u)
			{
				failure = std::string("LoadLibraryA failed: ") + dll_name;
				break;
			}

			auto* thunk = reinterpret_cast<std::uint32_t*>(
				image.data() + (descriptor->OriginalFirstThunk ? descriptor->OriginalFirstThunk : descriptor->FirstThunk));
			auto* iat = reinterpret_cast<std::uint32_t*>(image.data() + descriptor->FirstThunk);

			for (std::size_t i = 0; thunk[i]; ++i)
			{
				const std::uint32_t entry = thunk[i];
				std::uint32_t address = 0;

				if (entry & 0x80000000u)
				{
					remote_call(ctx, get_proc_address, module, entry & 0xFFFFu, 0, &address);
				}
				else
				{
					const char* function = reinterpret_cast<const char*>(image.data() + (entry & 0x7FFFFFFFu) + 2);
					const std::uint32_t function_pointer = push_scratch(ctx, function);
					if (function_pointer)
						remote_call(ctx, get_proc_address, module, function_pointer, 0, &address);
				}

				if (!address)
				{
					failure = std::string("GetProcAddress failed in ") + dll_name;
					break;
				}

				iat[i] = address;
				++resolved;
			}

			if (!failure.empty())
				break;

			++descriptor;
		}
	}

	if (!failure.empty())
	{
		CloseHandle(process);
		return failure;
	}

	// 6) upload the finished image
	if (!WriteProcessMemory(process, image_remote, image.data(), size_of_image, nullptr))
	{
		CloseHandle(process);
		return "WriteProcessMemory (image) failed";
	}

	mm_log("imports resolved=%u failure=%s", (unsigned)resolved, failure.empty() ? "-" : failure.c_str());

	// 6b) 按节设置页属性: 整个映像 RWX 会让 SafeSEH 判定处理器无效(0xC00001A5)。
	{
		DWORD old = 0;
		VirtualProtectEx(process, image_remote, size_of_headers, PAGE_READONLY, &old);

		for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i)
		{
			const IMAGE_SECTION_HEADER& section = sections[i];
			if (!section.VirtualAddress || !section.Misc.VirtualSize)
				continue;

			DWORD protect = PAGE_READONLY;
			const DWORD flags = section.Characteristics;
			if (flags & IMAGE_SCN_MEM_EXECUTE)
				protect = (flags & IMAGE_SCN_MEM_WRITE) ? PAGE_EXECUTE_READWRITE : PAGE_EXECUTE_READ;
			else if (flags & IMAGE_SCN_MEM_WRITE)
				protect = PAGE_READWRITE;

			VirtualProtectEx(process,
				reinterpret_cast<void*>(static_cast<std::uintptr_t>(remote_base + section.VirtualAddress)),
				(section.Misc.VirtualSize ? section.Misc.VirtualSize : section.SizeOfRawData), protect, &old);
		}
	}

	// 7) TLS: 分配索引 + 写回 AddressOfIndex + 给已存在的线程建 TLS 块
	std::uint16_t tls_index = 0xFFFF;
	const IMAGE_DATA_DIRECTORY& tls_dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS];
	if (tls_dir.VirtualAddress && tls_dir.Size)
	{
		const auto* tls = reinterpret_cast<const IMAGE_TLS_DIRECTORY32*>(image.data() + tls_dir.VirtualAddress);
		// 手动映射下加载器不会给本模块的线程建 TLS 块, 写一个没人管理的索引
		// 会让工作线程读到垃圾指针; 这里保持镜像里的索引值(0), 走主线程的 TLS 槽。
		if (false && tls->AddressOfIndex && tls_alloc)
		{
			std::uint32_t index = 0;
			if (remote_call(ctx, tls_alloc, 0, 0, 0, &index) && index != 0xFFFFFFFFu)
			{
				tls_index = static_cast<std::uint16_t>(index);
				const std::uint32_t index_address = remote_base + (tls->AddressOfIndex - preferred_base);
				WriteProcessMemory(process, reinterpret_cast<void*>(static_cast<std::uintptr_t>(index_address)),
					&index, sizeof(index), nullptr);

				const std::uint32_t template_rva = tls->StartAddressOfRawData - preferred_base;
				const std::uint32_t template_size = tls->EndAddressOfRawData - tls->StartAddressOfRawData;
				setup_tls_blocks(process, pid, index, template_rva, template_size, image);
			}
		}
	}

	// 8) 模块先登记进 PEB: DllMain 里创建的线程要靠这份链表拿到 TLS 块。
	// 不在 LDR 项里声明 TLS: 加载器会按模块表给新线程分配 TLS, 而我们伪造的
	// LDR_DATA_TABLE_ENTRY 字段不全, 走加载器的 TLS 逻辑会在 ntdll 里崩。
	// 本模块的 TLS 索引/线程块由下面的入口桩自己维护。
	// PEB 登记实测会让内核在创建线程时于 ntdll 数据区崩溃(LdrpHashTable 之外还有
	// LdrpModuleIndex 等内部结构), 默认关闭; 设置 GS_PEB=1 可做实验。
	register_module_in_peb(ctx, remote_base, size_of_image, remote_base + entry_rva, 0xFFFF, module_name);

	// 9) 入口调用桩: 先给当前线程挂上本模块的 TLS 块, 再调 DllMainCRTStartup。
	//    (NtQueryInformationThread 被拦截, 没法在注入器侧填所有线程的 TLS, 所以让
	//     真正执行 DllMain 的那个线程自己挂。)
	std::uint32_t entry_result = 0;
	{
		std::uint32_t tls_block = 0;
		if (tls_dir.VirtualAddress && tls_dir.Size && tls_index != 0xFFFF)
		{
			const auto* tls = reinterpret_cast<const IMAGE_TLS_DIRECTORY32*>(image.data() + tls_dir.VirtualAddress);
			std::uint32_t template_size = tls->EndAddressOfRawData - tls->StartAddressOfRawData;
			if (template_size == 0)
				template_size = sizeof(void*);

			void* block = VirtualAllocEx(process, nullptr, template_size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
			if (block)
			{
				tls_block = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(block));
				const std::uint32_t template_rva = tls->StartAddressOfRawData - preferred_base;
				if (template_rva + template_size <= image.size())
					WriteProcessMemory(process, block, image.data() + template_rva, template_size, nullptr);
			}
		}

		const std::uint32_t stub = ctx.stub + 0x1400;
		unsigned char code[64] = {};
		std::size_t at = 0;
		code[at++] = 0x55;                                        // push ebp
		code[at++] = 0x8B; code[at++] = 0xEC;                     // mov ebp,esp
		if (tls_block)
		{
			code[at++] = 0x64; code[at++] = 0xA1; code[at++] = 0x2C; code[at++] = 0x00; code[at++] = 0x00; code[at++] = 0x00;
			// mov eax, fs:[0x2C]
			code[at++] = 0xB9;                                    // mov ecx, index
			std::memcpy(code + at, &tls_index, 2);
			code[at + 2] = 0x00; code[at + 3] = 0x00;
			at += 4;
			code[at++] = 0xC7; code[at++] = 0x04; code[at++] = 0x88; // mov dword ptr [eax+ecx*4], block
			std::memcpy(code + at, &tls_block, 4);
			at += 4;
		}

		code[at++] = 0x6A; code[at++] = 0x00;                     // push 0 (lpvReserved)
		code[at++] = 0x6A; code[at++] = 0x01;                     // push 1 (DLL_PROCESS_ATTACH)
		code[at++] = 0x68;                                        // push hinstDLL
		std::memcpy(code + at, &remote_base, 4);
		at += 4;
		code[at++] = 0xB8;                                        // mov eax, entry
		const std::uint32_t entry_address = remote_base + entry_rva;
		std::memcpy(code + at, &entry_address, 4);
		at += 4;
		code[at++] = 0xFF; code[at++] = 0xD0;                     // call eax
		code[at++] = 0x8B; code[at++] = 0xE5;                     // mov esp,ebp
		code[at++] = 0x5D;                                        // pop ebp
		code[at++] = 0xC3;                                        // ret

		mm_log("tls_index=%u tls_block=%08X stub=%08X code_len=%u entry=%08X",
			(unsigned)tls_index, (unsigned)tls_block, (unsigned)stub, (unsigned)at,
			(unsigned)(remote_base + entry_rva));

		if (!WriteProcessMemory(process, reinterpret_cast<void*>(static_cast<std::uintptr_t>(stub)),
			code, at, nullptr) || !remote_call(ctx, stub, 0, 0, 0, &entry_result))
		{
			CloseHandle(process);
			return "entry point call failed";
		}
	}

	mm_log("entry_result=%08X", (unsigned)entry_result);

	if (!entry_result)
	{
		CloseHandle(process);
		return "DllMain returned FALSE";
	}

	CloseHandle(process);
	return std::string();
}


// 写文件 -> 在目标里 LoadLibraryW，返回空串表示成功。
static bool write_image_file(const std::wstring& path, const std::vector<std::uint8_t>& image)
{
	HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
		CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE)
		return false;
	DWORD written = 0;
	const bool wrote = WriteFile(file, image.data(), (DWORD)image.size(), &written, nullptr) != FALSE;
	CloseHandle(file);
	return wrote && written == image.size();
}

// LoadLibraryW 返回非 0 不代表模块真的进了加载器链表(有的保护会伪造句柄),
// 所以每次加载后都用 Toolhelp 回读模块表确认。
static bool module_loaded_at(DWORD pid, std::uint32_t base)
{
	if (!base)
		return false;

	HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
	if (snapshot == INVALID_HANDLE_VALUE)
		return false;

	MODULEENTRY32W entry = {};
	entry.dwSize = sizeof(entry);

	bool found = false;
	if (Module32FirstW(snapshot, &entry))
	{
		do
		{
			if (static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(entry.modBaseAddr)) == base)
			{
				found = true;
				break;
			}
		} while (Module32NextW(snapshot, &entry));
	}

	CloseHandle(snapshot);
	return found;
}

static std::string load_library_from(DWORD pid, const std::wstring& path, std::uint32_t* last_error)
{
	if (last_error)
		*last_error = 0;

	HANDLE process = nullptr;
	for (int attempt = 0; attempt < 40 && !process; ++attempt)
	{
		process = OpenProcess(PROCESS_ALL_ACCESS, FALSE, pid);
		if (!process)
			Sleep(100);
	}
	if (!process)
		return "OpenProcess failed";

	if (!wait_for_process_modules(pid, 20000))
	{
		CloseHandle(process);
		return "target modules not ready (game still starting?)";
	}

	LPVOID work = VirtualAllocEx(process, nullptr, 0x2000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
	if (!work)
	{
		CloseHandle(process);
		return "VirtualAllocEx (stub) failed";
	}

	remote_ctx_t ctx;
	ctx.process = process;
	ctx.stub = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(work));
	ctx.packet = ctx.stub + 0x100;
	ctx.scratch = ctx.stub + 0x200;
	ctx.get_last_error = remote_export(pid, "kernel32.dll", "GetLastError");

	if (!WriteProcessMemory(process, reinterpret_cast<void*>(static_cast<std::uintptr_t>(ctx.stub)),
		kCallStub, sizeof(kCallStub), nullptr))
	{
		CloseHandle(process);
		return "WriteProcessMemory (stub) failed";
	}

	const std::uint32_t load_library_w = remote_export(pid, "kernel32.dll", "LoadLibraryW");
	const std::uint32_t load_library_ex_w = remote_export(pid, "kernel32.dll", "LoadLibraryExW");
	if (!load_library_w && !load_library_ex_w)
	{
		CloseHandle(process);
		return "failed to resolve LoadLibrary in target";
	}

	const std::size_t path_bytes = (path.size() + 1) * sizeof(wchar_t);
	if (path_bytes > 0x800)
	{
		CloseHandle(process);
		return "dll path too long";
	}
	if (!WriteProcessMemory(process, reinterpret_cast<void*>(static_cast<std::uintptr_t>(ctx.scratch)),
		path.c_str(), path_bytes, nullptr))
	{
		CloseHandle(process);
		return "WriteProcessMemory (path) failed";
	}

	std::uint32_t error_code = 0;

	// 1) LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS
	//    游戏进程限制过 DLL 搜索目录, 只有带这两个标志才会接受显式给出的路径。
	if (load_library_ex_w)
	{
		std::uint32_t module = 0;
		std::uint32_t error = 0;
		if (remote_call(ctx, load_library_ex_w, ctx.scratch, 0, 0x1100u, &module, &error) &&
			module && module < 0xC0000000u && module_loaded_at(pid, module))
		{
			CloseHandle(process);
			return std::string();
		}
		error_code = error;
	}

	// 2) LoadLibraryW; 被 inline hook(E9) 时用"原始 5 字节 + 跳回"的蹦床执行真实代码
	std::uint32_t loader_entry = load_library_w;
	if (load_library_w)
	{
		unsigned char remote_head[8] = {};
		unsigned char local_head[8] = {};
		const FARPROC local_load_library = GetProcAddress(GetModuleHandleA("kernel32.dll"), "LoadLibraryW");
		if (local_load_library)
			std::memcpy(local_head, reinterpret_cast<const void*>(local_load_library), sizeof(local_head));
		ReadProcessMemory(process, reinterpret_cast<void*>(static_cast<std::uintptr_t>(load_library_w)),
			remote_head, sizeof(remote_head), nullptr);

		if (remote_head[0] == 0xE9 && local_head[0] != 0xE9)
		{
			const std::uint32_t trampoline = ctx.stub + 0x1200;
			unsigned char code[10] = {};
			std::memcpy(code, local_head, 5);
			code[5] = 0xE9;
			const std::int32_t back = static_cast<std::int32_t>(load_library_w + 5) -
				static_cast<std::int32_t>(trampoline + 10);
			std::memcpy(code + 6, &back, sizeof(back));
			if (WriteProcessMemory(process, reinterpret_cast<void*>(static_cast<std::uintptr_t>(trampoline)),
				code, sizeof(code), nullptr))
				loader_entry = trampoline;
		}
	}

	if (loader_entry)
	{
		std::uint32_t module = 0;
		std::uint32_t error = 0;
		if (remote_call(ctx, loader_entry, ctx.scratch, 0, 0, &module, &error) &&
			module && module < 0xC0000000u && module_loaded_at(pid, module))
		{
			CloseHandle(process);
			return std::string();
		}
		error_code = error;
	}

	// 3) LoadLibraryExW + LOAD_WITH_ALTERED_SEARCH_PATH
	if (load_library_ex_w)
	{
		std::uint32_t module = 0;
		std::uint32_t error = 0;
		if (remote_call(ctx, load_library_ex_w, ctx.scratch, 0, 0x8u, &module, &error) &&
			module && module < 0xC0000000u && module_loaded_at(pid, module))
		{
			CloseHandle(process);
			return std::string();
		}
		error_code = error;
	}

	// 4) ntdll!LdrLoadDll(绕过 kernel32 上的 LoadLibrary hook)
	const std::uint32_t ldr_load_dll = remote_export(pid, "ntdll.dll", "LdrLoadDll");
	if (ldr_load_dll)
	{
		const std::uint32_t unicode_string = ctx.stub + 0xA00;
		const std::uint32_t out_base = ctx.stub + 0xA20;

		struct remote_unicode_string_t
		{
			std::uint16_t length;
			std::uint16_t maximum_length;
			std::uint32_t buffer;
		};
		remote_unicode_string_t dll_name = {};
		dll_name.length = static_cast<std::uint16_t>(path.size() * sizeof(wchar_t));
		dll_name.maximum_length = static_cast<std::uint16_t>((path.size() + 1) * sizeof(wchar_t));
		dll_name.buffer = ctx.scratch;

		const std::uint32_t zero = 0;
		WriteProcessMemory(process, reinterpret_cast<void*>(static_cast<std::uintptr_t>(unicode_string)),
			&dll_name, sizeof(dll_name), nullptr);
		WriteProcessMemory(process, reinterpret_cast<void*>(static_cast<std::uintptr_t>(out_base)),
			&zero, sizeof(zero), nullptr);

		std::uint32_t status = 0;
		std::uint32_t module = 0;
		if (remote_call(ctx, ldr_load_dll, 0, 0, unicode_string, &status, nullptr, out_base))
			ReadProcessMemory(process, reinterpret_cast<void*>(static_cast<std::uintptr_t>(out_base)),
				&module, sizeof(module), nullptr);

		if (status == 0 && module && module_loaded_at(pid, module))
		{
			CloseHandle(process);
			return std::string();
		}
	}

	CloseHandle(process);
	if (last_error)
		*last_error = error_code;
	return "LoadLibrary failed in target";
}

std::string inject_dll(DWORD pid, const std::vector<std::uint8_t>& image, const wchar_t* tag)
{
	if (image.empty())
		return "empty dll image";

	cleanup_stale_temp_dlls();

	wchar_t name[128] = {};
	swprintf_s(name, _countof(name), L"gs_%s_%lu_%lu.dll",
		(tag && *tag) ? tag : L"dll", (unsigned long)pid, (unsigned long)GetTickCount());

	// 游戏进程限制从普通目录加载 DLL, 依次尝试:
	//   %SystemRoot%\\Temp  ->  %TEMP%  ->  csgo.exe 所在目录
	std::vector<std::wstring> directories;
	wchar_t windows_directory[MAX_PATH] = {};
	if (GetWindowsDirectoryW(windows_directory, MAX_PATH))
	{
		const std::wstring system_temp = std::wstring(windows_directory) + L"\\Temp";
		CreateDirectoryW(system_temp.c_str(), nullptr);
		directories.push_back(system_temp);
	}
	wchar_t temp_directory[MAX_PATH] = {};
	if (GetTempPathW(MAX_PATH, temp_directory))
		directories.push_back(temp_directory);

	const std::wstring game_exe = find_csgo_exe();
	if (!game_exe.empty())
	{
		const std::size_t slash = game_exe.find_last_of(L'\\');
		if (slash != std::wstring::npos)
			directories.push_back(game_exe.substr(0, slash + 1));
	}

	std::uint32_t last_error = 0;
	for (const std::wstring& directory : directories)
	{
		const std::wstring file = directory + name;
		if (!write_image_file(file, image))
			continue;

		const std::string error = load_library_from(pid, file, &last_error);
		DeleteFileW(file.c_str());
		if (error.empty())
		{
			// 映像已映射, 运行期删不掉; 登记成下次开机删除, 避免长期留在磁盘上。
			MoveFileExW(file.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
			return std::string();
		}
	}

	char message[256] = {};
	_snprintf_s(message, _countof(message), _TRUNCATE, "LoadLibrary failed in target (err=%lu)",
		(unsigned long)last_error);
	return message;
}

} // namespace loader
