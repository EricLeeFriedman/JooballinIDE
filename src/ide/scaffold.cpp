// scaffold.cpp - new solution and project files, and adding projects to
// solution files.
#include "ide/scaffold.h"
#include "base/platform.h"
#include "base/text.h"
#include "base/hash.h"
#include "base/xml.h"

#include <stdio.h>

#define SCAFFOLD_CPP_TYPE_GUID "{8BC9CEB8-8B4A-11D0-8D11-00A0C91BC942}"
#define SCAFFOLD_CSHARP_TYPE_GUID "{9A19103F-16F7-4668-BE54-9A1E7A4F7556}"
// Solution configurations read from a .sln (more are left unmapped).
#define SCAFFOLD_MAX_CONFIGS 256

// ---------------------------------------------------------------------------
// Text appended piece by piece to the end of an arena.

struct ScaffoldText {
    Arena* arena;
    char*  start;
    char*  end;
    b32    failed;
};

static void st_begin(ScaffoldText* t, Arena* arena) {
    t->arena = arena;
    t->start = (char*)arena_push(arena, 0, 1);
    t->end = t->start;
    t->failed = t->start == 0;
}

static void st_put(ScaffoldText* t, String s) {
    if (t->failed || !s.len) return;
    char* dest = (char*)arena_push(t->arena, s.len, 1);
    // Pieces must follow each other (a chunked arena may jump).
    if (!dest || dest != t->end) {
        t->failed = 1;
        return;
    }
    memcpy(dest, s.data, s.len);
    t->end += s.len;
}

static void st_cstr(ScaffoldText* t, const char* s) {
    st_put(t, str_cstr(s));
}

// Template text: every '\n' becomes `nl`.
static void st_lines(ScaffoldText* t, const char* text, String nl) {
    String s = str_cstr(text);
    u32 start = 0;
    for (u32 i = 0; i < s.len; ++i) {
        if (s.data[i] != '\n') continue;
        st_put(t, str_make(s.data + start, i - start));
        st_put(t, nl);
        start = i + 1;
    }
    st_put(t, str_skip(s, start));
}

// Text escaped for an XML attribute value or element.
static void st_xml(ScaffoldText* t, String s) {
    u32 start = 0;
    for (u32 i = 0; i < s.len; ++i) {
        const char* entity = 0;
        switch (s.data[i]) {
        case '&': entity = "&amp;"; break;
        case '<': entity = "&lt;"; break;
        case '>': entity = "&gt;"; break;
        case '"': entity = "&quot;"; break;
        case '\'': entity = "&apos;"; break;
        default: break;
        }
        if (!entity) continue;
        st_put(t, str_make(s.data + start, i - start));
        st_cstr(t, entity);
        start = i + 1;
    }
    st_put(t, str_skip(s, start));
}

// The text, zero terminated, or an empty string when something did not fit.
static String st_end(ScaffoldText* t) {
    char* terminator = t->failed ? 0 : (char*)arena_push(t->arena, 1, 1);
    if (!terminator || terminator != t->end) return str_make("", 0);
    *terminator = 0;
    return str_make(t->start, (u32)(t->end - t->start));
}

// ---------------------------------------------------------------------------
// Names and paths.

const char* scaffold_check_name(String name) {
    if (!name.len) return "Enter a name.";
    if (name.len > SCAFFOLD_NAME_MAX) return "The name is too long.";
    for (u32 i = 0; i < name.len; ++i) {
        u8 c = (u8)name.data[i];
        if (c < 32 || c == 127) return "Names cannot contain control characters.";
        if (c < 128 && strchr("/?:&\\*\"<>|#%", (char)c)) {
            return "Names cannot contain any of these characters: / ? : & \\ * \" < > | # %";
        }
    }
    if (name.data[0] == ' ') return "Names cannot start with a space.";
    char last = name.data[name.len - 1];
    if (last == ' ' || last == '.') return "Names cannot end with a space or a period.";
    // Windows reserves device names, with any extension.
    u32 dot = str_find_char(name, '.', 0);
    String stem = dot == INVALID_INDEX ? name : str_prefix(name, dot);
    static const char* const reserved[] = { "CON", "PRN", "AUX", "NUL" };
    for (u32 i = 0; i < ARRAY_COUNT(reserved); ++i) {
        if (str_eq_nocase(stem, str_cstr(reserved[i]))) return "The name is reserved by Windows.";
    }
    if (stem.len == 4 && (str_starts_with_nocase(stem, STR("COM")) || str_starts_with_nocase(stem, STR("LPT"))) &&
        stem.data[3] >= '0' && stem.data[3] <= '9') {
        return "The name is reserved by Windows.";
    }
    return 0;
}

const char* scaffold_check_location(String location) {
    if (!location.len) return "Enter a location.";
    if (!path_is_absolute(location)) return "The location must be a full path, such as C:\\Projects.";
    for (u32 i = 0; i < location.len; ++i) {
        u8 c = (u8)location.data[i];
        if (c < 32 || c == 127) return "The location cannot contain control characters.";
        if (c < 128 && strchr("<>\"|?*", (char)c)) {
            return "The location cannot contain any of these characters: < > \" | ? *";
        }
        if (c == ':' && i != 1) return "The location can only have a colon after its drive letter.";
    }
    return 0;
}

static const char* scaffold_extension(u32 kind, b32 slnx) {
    switch (kind) {
    case SCAFFOLD_SOLUTION: return slnx ? ".slnx" : ".sln";
    case SCAFFOLD_CPP_PROJECT: return ".vcxproj";
    case SCAFFOLD_CSHARP_PROJECT: return ".csproj";
    default: return "";
    }
}

String scaffold_path(Arena* arena, String location, String name, u32 kind, b32 slnx) {
    while (location.len && char_is_sep(location.data[location.len - 1])) --location.len;
    ScaffoldText t;
    st_begin(&t, arena);
    st_put(&t, location);
    st_cstr(&t, PATH_SEP_STR);
    st_put(&t, name);
    st_cstr(&t, PATH_SEP_STR);
    st_put(&t, name);
    st_cstr(&t, scaffold_extension(kind, slnx));
    return st_end(&t);
}

// splitmix64: every seed gives a well mixed sequence.
static u64 scaffold_next(u64* state) {
    u64 z = (*state += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

ScaffoldGuid scaffold_guid(u64 seed) {
    ScaffoldGuid guid;
    u64 state = seed;
    u64 halves[2] = { scaffold_next(&state), scaffold_next(&state) };
    for (u32 i = 0; i < 16; ++i) guid.bytes[i] = (u8)(halves[i / 8] >> ((i % 8) * 8));
    guid.bytes[6] = (u8)((guid.bytes[6] & 0x0F) | 0x40);   // version 4
    guid.bytes[8] = (u8)((guid.bytes[8] & 0x3F) | 0x80);   // RFC 4122 variant
    return guid;
}

void scaffold_guid_format(ScaffoldGuid guid, b32 upper, b32 braces, char* out) {
    const char* digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    u32 n = 0;
    if (braces) out[n++] = '{';
    for (u32 i = 0; i < 16; ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) out[n++] = '-';
        out[n++] = digits[guid.bytes[i] >> 4];
        out[n++] = digits[guid.bytes[i] & 15];
    }
    if (braces) out[n++] = '}';
    out[n] = 0;
}

// The next path component after *at (separators skipped); 0 at the end.
static b32 scaffold_component(String path, u32* at, String* out) {
    u32 i = *at;
    while (i < path.len && char_is_sep(path.data[i])) ++i;
    if (i >= path.len) {
        *at = i;
        return 0;
    }
    u32 start = i;
    while (i < path.len && !char_is_sep(path.data[i])) ++i;
    *out = str_make(path.data + start, i - start);
    *at = i;
    return 1;
}

String scaffold_relative_path(Arena* arena, String from_dir, String to, char sep) {
    char sep_text[2] = { sep, 0 };
    ScaffoldText t;
    st_begin(&t, arena);
    // Skip the components both share.
    u32 from_at = 0, to_at = 0;
    u32 shared = 0;
    String a = str_make("", 0);
    String b = str_make("", 0);
    for (;;) {
        u32 from_next = from_at, to_next = to_at;
        if (!scaffold_component(from_dir, &from_next, &a) || !scaffold_component(to, &to_next, &b)) break;
        if (!str_eq_nocase(a, b)) break;
        from_at = from_next;
        to_at = to_next;
        ++shared;
    }
    b32 rooted_alike = from_dir.len && to.len && char_is_sep(from_dir.data[0]) == char_is_sep(to.data[0]);
    if (shared == 0 || !rooted_alike) {
        // Different drives (or roots): the full path, with `sep`.
        u32 start = 0;
        for (u32 i = 0; i <= to.len; ++i) {
            if (i < to.len && !char_is_sep(to.data[i])) continue;
            st_put(&t, str_make(to.data + start, i - start));
            if (i < to.len) st_cstr(&t, sep_text);
            start = i + 1;
        }
        return st_end(&t);
    }
    while (scaffold_component(from_dir, &from_at, &a)) {
        st_cstr(&t, "..");
        st_cstr(&t, sep_text);
    }
    b32 first = 1;
    while (scaffold_component(to, &to_at, &b)) {
        if (!first) st_cstr(&t, sep_text);
        st_put(&t, b);
        first = 0;
    }
    return st_end(&t);
}

// ---------------------------------------------------------------------------
// New files.

static const String k_crlf = { "\r\n", 2 };

String scaffold_solution_text(Arena* arena, b32 slnx, ScaffoldGuid solution_guid) {
    ScaffoldText t;
    st_begin(&t, arena);
    if (slnx) {
        st_lines(&t, "<Solution />\n", k_crlf);
        return st_end(&t);
    }
    char guid[39];
    scaffold_guid_format(solution_guid, 1, 1, guid);
    st_cstr(&t, "\xEF\xBB\xBF");
    st_lines(&t,
             "\n"
             "Microsoft Visual Studio Solution File, Format Version 12.00\n"
             "# Visual Studio Version 18\n"
             "VisualStudioVersion = 18.0.0.0\n"
             "MinimumVisualStudioVersion = 10.0.40219.1\n"
             "Global\n"
             "\tGlobalSection(SolutionProperties) = preSolution\n"
             "\t\tHideSolutionNode = FALSE\n"
             "\tEndGlobalSection\n"
             "\tGlobalSection(ExtensibilityGlobals) = postSolution\n"
             "\t\tSolutionGuid = ",
             k_crlf);
    st_cstr(&t, guid);
    st_lines(&t,
             "\n"
             "\tEndGlobalSection\n"
             "EndGlobal\n",
             k_crlf);
    return st_end(&t);
}

// Visual Studio's Empty Project template, or (SCAFFOLD_STATIC_LIBRARY) its
// Static Library template without the precompiled header, or
// (SCAFFOLD_WINDOWS_APP) its Windows Desktop Application's project settings
// without the resources. The toolset is the one of the MSBuild that builds
// it, so the project builds with Visual Studio 2026 as well as with an older
// Visual Studio found instead.
String scaffold_vcxproj_text(Arena* arena, String name, ScaffoldGuid project_guid, u32 flags) {
    b32 static_library = (flags & SCAFFOLD_STATIC_LIBRARY) != 0;
    b32 windows = !static_library && (flags & SCAFFOLD_WINDOWS_APP) != 0;
    static const char* const configurations[] = { "Debug", "Release" };
    static const char* const platforms[] = { "Win32", "x64" };
    char guid[39];
    scaffold_guid_format(project_guid, 0, 1, guid);
    ScaffoldText t;
    st_begin(&t, arena);
    st_cstr(&t, "\xEF\xBB\xBF");
    st_lines(&t,
             "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
             "<Project DefaultTargets=\"Build\" xmlns=\"http://schemas.microsoft.com/developer/msbuild/2003\">\n"
             "  <ItemGroup Label=\"ProjectConfigurations\">\n",
             k_crlf);
    for (u32 p = 0; p < ARRAY_COUNT(platforms); ++p) {
        for (u32 c = 0; c < ARRAY_COUNT(configurations); ++c) {
            char block[512];
            snprintf(block, sizeof(block),
                     "    <ProjectConfiguration Include=\"%s|%s\">\n"
                     "      <Configuration>%s</Configuration>\n"
                     "      <Platform>%s</Platform>\n"
                     "    </ProjectConfiguration>\n",
                     configurations[c], platforms[p], configurations[c], platforms[p]);
            st_lines(&t, block, k_crlf);
        }
    }
    st_lines(&t,
             "  </ItemGroup>\n"
             "  <PropertyGroup Label=\"Globals\">\n"
             "    <VCProjectVersion>18.0</VCProjectVersion>\n"
             "    <Keyword>Win32Proj</Keyword>\n"
             "    <ProjectGuid>",
             k_crlf);
    st_cstr(&t, guid);
    st_lines(&t,
             "</ProjectGuid>\n"
             "    <RootNamespace>",
             k_crlf);
    st_xml(&t, name);
    st_lines(&t,
             "</RootNamespace>\n"
             "    <WindowsTargetPlatformVersion>10.0</WindowsTargetPlatformVersion>\n"
             "  </PropertyGroup>\n"
             "  <Import Project=\"$(VCTargetsPath)\\Microsoft.Cpp.Default.props\" />\n",
             k_crlf);
    for (u32 p = 0; p < ARRAY_COUNT(platforms); ++p) {
        for (u32 c = 0; c < ARRAY_COUNT(configurations); ++c) {
            b32 debug = c == 0;
            char block[1024];
            snprintf(block, sizeof(block),
                     "  <PropertyGroup Condition=\"'$(Configuration)|$(Platform)'=='%s|%s'\" Label=\"Configuration\">\n"
                     "    <ConfigurationType>%s</ConfigurationType>\n"
                     "    <UseDebugLibraries>%s</UseDebugLibraries>\n"
                     "    <PlatformToolset>$(DefaultPlatformToolset)</PlatformToolset>\n"
                     "%s"
                     "    <CharacterSet>Unicode</CharacterSet>\n"
                     "  </PropertyGroup>\n",
                     configurations[c], platforms[p], static_library ? "StaticLibrary" : "Application",
                     debug ? "true" : "false",
                     debug ? "" : "    <WholeProgramOptimization>true</WholeProgramOptimization>\n");
            st_lines(&t, block, k_crlf);
        }
    }
    st_lines(&t,
             "  <Import Project=\"$(VCTargetsPath)\\Microsoft.Cpp.props\" />\n"
             "  <ImportGroup Label=\"ExtensionSettings\">\n"
             "  </ImportGroup>\n"
             "  <ImportGroup Label=\"Shared\">\n"
             "  </ImportGroup>\n",
             k_crlf);
    for (u32 p = 0; p < ARRAY_COUNT(platforms); ++p) {
        for (u32 c = 0; c < ARRAY_COUNT(configurations); ++c) {
            char block[512];
            snprintf(block, sizeof(block),
                     "  <ImportGroup Label=\"PropertySheets\" Condition=\"'$(Configuration)|$(Platform)'=='%s|%s'\">\n"
                     "    <Import Project=\"$(UserRootDir)\\Microsoft.Cpp.$(Platform).user.props\" "
                     "Condition=\"exists('$(UserRootDir)\\Microsoft.Cpp.$(Platform).user.props')\" "
                     "Label=\"LocalAppDataPlatform\" />\n"
                     "  </ImportGroup>\n",
                     configurations[c], platforms[p]);
            st_lines(&t, block, k_crlf);
        }
    }
    st_lines(&t, "  <PropertyGroup Label=\"UserMacros\" />\n", k_crlf);
    for (u32 p = 0; p < ARRAY_COUNT(platforms); ++p) {
        for (u32 c = 0; c < ARRAY_COUNT(configurations); ++c) {
            b32 debug = c == 0;
            char block[2048];
            snprintf(block, sizeof(block),
                     "  <ItemDefinitionGroup Condition=\"'$(Configuration)|$(Platform)'=='%s|%s'\">\n"
                     "    <ClCompile>\n"
                     "      <WarningLevel>Level3</WarningLevel>\n"
                     "%s"
                     "      <SDLCheck>true</SDLCheck>\n"
                     "      <PreprocessorDefinitions>%s%s;%s;%%(PreprocessorDefinitions)</PreprocessorDefinitions>\n"
                     "      <ConformanceMode>true</ConformanceMode>\n"
                     "    </ClCompile>\n"
                     "    <Link>\n"
                     "%s"
                     "%s"
                     "      <GenerateDebugInformation>true</GenerateDebugInformation>\n"
                     "    </Link>\n"
                     "  </ItemDefinitionGroup>\n",
                     configurations[c], platforms[p],
                     debug ? "" : "      <FunctionLevelLinking>true</FunctionLevelLinking>\n"
                                  "      <IntrinsicFunctions>true</IntrinsicFunctions>\n",
                     p == 0 ? "WIN32;" : "", debug ? "_DEBUG" : "NDEBUG",
                     static_library ? "_LIB" : windows ? "_WINDOWS" : "_CONSOLE",
                     static_library ? "" : windows ? "      <SubSystem>Windows</SubSystem>\n"
                                                   : "      <SubSystem>Console</SubSystem>\n",
                     debug ? "" : "      <EnableCOMDATFolding>true</EnableCOMDATFolding>\n"
                                  "      <OptimizeReferences>true</OptimizeReferences>\n");
            st_lines(&t, block, k_crlf);
        }
    }
    st_lines(&t,
             "  <Import Project=\"$(VCTargetsPath)\\Microsoft.Cpp.targets\" />\n"
             "  <ImportGroup Label=\"ExtensionTargets\">\n"
             "  </ImportGroup>\n"
             "</Project>\n",
             k_crlf);
    return st_end(&t);
}

// The filters of Visual Studio's Empty Project, with their well-known
// identifiers.
String scaffold_filters_text(Arena* arena) {
    ScaffoldText t;
    st_begin(&t, arena);
    st_cstr(&t, "\xEF\xBB\xBF");
    st_lines(&t,
             "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
             "<Project ToolsVersion=\"4.0\" xmlns=\"http://schemas.microsoft.com/developer/msbuild/2003\">\n"
             "  <ItemGroup>\n"
             "    <Filter Include=\"Source Files\">\n"
             "      <UniqueIdentifier>{4FC737F1-C7A5-4376-A066-2A32D752A2FF}</UniqueIdentifier>\n"
             "      <Extensions>cpp;c;cc;cxx;c++;cppm;ixx;def;odl;idl;hpj;bat;asm;asmx</Extensions>\n"
             "    </Filter>\n"
             "    <Filter Include=\"Header Files\">\n"
             "      <UniqueIdentifier>{93995380-89BD-4b04-88EB-625FBE52EBFB}</UniqueIdentifier>\n"
             "      <Extensions>h;hh;hpp;hxx;h++;hm;inl;inc;ipp;xsd</Extensions>\n"
             "    </Filter>\n"
             "    <Filter Include=\"Resource Files\">\n"
             "      <UniqueIdentifier>{67DA6AB6-F800-4c08-8B7A-83BB121AAD01}</UniqueIdentifier>\n"
             "      <Extensions>rc;ico;cur;bmp;dlg;rc2;rct;bin;rgs;gif;jpg;jpeg;jpe;resx;tiff;tif;png;wav;"
             "mfcribbon-ms</Extensions>\n"
             "    </Filter>\n"
             "  </ItemGroup>\n"
             "</Project>\n",
             k_crlf);
    return st_end(&t);
}

// Visual Studio 2026's Console App: an SDK-style program for its .NET. It
// needs an entry point to build (Program.cs, or any file with top-level
// statements or a Main method).
String scaffold_csproj_text(Arena* arena) {
    ScaffoldText t;
    st_begin(&t, arena);
    st_lines(&t,
             "<Project Sdk=\"Microsoft.NET.Sdk\">\n"
             "\n"
             "  <PropertyGroup>\n"
             "    <OutputType>Exe</OutputType>\n"
             "    <TargetFramework>net10.0</TargetFramework>\n"
             "    <ImplicitUsings>enable</ImplicitUsings>\n"
             "    <Nullable>enable</Nullable>\n"
             "  </PropertyGroup>\n"
             "\n"
             "</Project>\n",
             k_crlf);
    return st_end(&t);
}

// The NuGet.Config next to a new C# project: no package sources and no
// vulnerability audit sources. Restoring a project without packages only
// writes obj\project.assets.json (the targeting packs come with the .NET
// SDK), and a project that does ask for a package fails to restore instead
// of downloading it.
String scaffold_nuget_config_text(Arena* arena) {
    ScaffoldText t;
    st_begin(&t, arena);
    st_lines(&t,
             "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
             "<configuration>\n"
             "  <!-- No package sources: restoring never downloads anything. -->\n"
             "  <packageSources>\n"
             "    <clear />\n"
             "  </packageSources>\n"
             "  <auditSources>\n"
             "    <clear />\n"
             "  </auditSources>\n"
             "</configuration>\n",
             k_crlf);
    return st_end(&t);
}

// The Console App's Program.cs. ImplicitUsings brings in System.
String scaffold_program_text(Arena* arena) {
    ScaffoldText t;
    st_begin(&t, arena);
    st_lines(&t,
             "// See https://aka.ms/new-console-template for more information\n"
             "Console.WriteLine(\"Hello, World!\");\n",
             k_crlf);
    return st_end(&t);
}

// Visual Studio's Windows Desktop Application without its resources (no
// .rc, icon, menu or About box): one file that builds with the template's
// settings (Unicode, warning level 3, SDL checks).
String scaffold_winmain_text(Arena* arena, String name) {
    ScaffoldText t;
    st_begin(&t, arena);
    st_cstr(&t, "\xEF\xBB\xBF// ");
    st_put(&t, name);
    st_lines(&t,
             ".cpp : Defines the entry point of the application.\n"
             "//\n"
             "// The linker's subsystem is Windows (/SUBSYSTEM:WINDOWS), so the program\n"
             "// starts at wWinMain and gets no console window.\n"
             "\n"
             "#ifndef WIN32_LEAN_AND_MEAN\n"
             "#define WIN32_LEAN_AND_MEAN\n"
             "#endif\n"
             "#include <windows.h>\n"
             "\n"
             "static const wchar_t kWindowClass[] = L\"MainWindow\";\n"
             "\n"
             "// Handles the messages sent to the main window.\n"
             "static LRESULT CALLBACK WndProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam)\n"
             "{\n"
             "    switch (message)\n"
             "    {\n"
             "    case WM_PAINT:\n"
             "    {\n"
             "        PAINTSTRUCT ps;\n"
             "        HDC hdc = BeginPaint(hWnd, &ps);\n"
             "        RECT client;\n"
             "        GetClientRect(hWnd, &client);\n"
             "        DrawTextW(hdc, L\"Hello, World!\", -1, &client, DT_CENTER | DT_VCENTER | DT_SINGLELINE);\n"
             "        EndPaint(hWnd, &ps);\n"
             "        return 0;\n"
             "    }\n"
             "    case WM_DESTROY:\n"
             "        PostQuitMessage(0);\n"
             "        return 0;\n"
             "    }\n"
             "    return DefWindowProcW(hWnd, message, wParam, lParam);\n"
             "}\n"
             "\n"
             "int APIENTRY wWinMain(_In_ HINSTANCE hInstance,\n"
             "                      _In_opt_ HINSTANCE hPrevInstance,\n"
             "                      _In_ LPWSTR    lpCmdLine,\n"
             "                      _In_ int       nCmdShow)\n"
             "{\n"
             "    UNREFERENCED_PARAMETER(hPrevInstance);\n"
             "    UNREFERENCED_PARAMETER(lpCmdLine);\n"
             "\n"
             "    WNDCLASSEXW wcex = {};\n"
             "    wcex.cbSize = sizeof(wcex);\n"
             "    wcex.style = CS_HREDRAW | CS_VREDRAW;\n"
             "    wcex.lpfnWndProc = WndProc;\n"
             "    wcex.hInstance = hInstance;\n"
             "    wcex.hIcon = LoadIconW(nullptr, IDI_APPLICATION);\n"
             "    wcex.hCursor = LoadCursorW(nullptr, IDC_ARROW);\n"
             "    wcex.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);\n"
             "    wcex.lpszClassName = kWindowClass;\n"
             "    wcex.hIconSm = wcex.hIcon;\n"
             "    if (!RegisterClassExW(&wcex))\n"
             "    {\n"
             "        return 1;\n"
             "    }\n"
             "\n"
             "    HWND hWnd = CreateWindowExW(0, kWindowClass, L\"",
             k_crlf);
    // The title, as the body of a wide string literal.
    for (u32 i = 0; i < name.len; ++i) {
        char c = name.data[i];
        if (c == '\\' || c == '"') st_cstr(&t, "\\");
        st_put(&t, str_make(name.data + i, 1));
    }
    st_lines(&t,
             "\", WS_OVERLAPPEDWINDOW,\n"
             "                                CW_USEDEFAULT, 0, CW_USEDEFAULT, 0, nullptr, nullptr, hInstance, nullptr);\n"
             "    if (!hWnd)\n"
             "    {\n"
             "        return 1;\n"
             "    }\n"
             "    ShowWindow(hWnd, nCmdShow);\n"
             "    UpdateWindow(hWnd);\n"
             "\n"
             "    MSG msg = {};\n"
             "    while (GetMessageW(&msg, nullptr, 0, 0) > 0)\n"
             "    {\n"
             "        TranslateMessage(&msg);\n"
             "        DispatchMessageW(&msg);\n"
             "    }\n"
             "    return (int)msg.wParam;\n"
             "}\n",
             k_crlf);
    return st_end(&t);
}

// The NuGet.Config once the project references a package: nuget.org is its
// only source (audits use it too), so a restore downloads what the project
// asks for from there and nowhere else.
String scaffold_nuget_online_text(Arena* arena) {
    ScaffoldText t;
    st_begin(&t, arena);
    st_lines(&t,
             "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
             "<configuration>\n"
             "  <packageSources>\n"
             "    <clear />\n"
             "    <add key=\"nuget.org\" value=\"https://api.nuget.org/v3/index.json\" protocolVersion=\"3\" />\n"
             "  </packageSources>\n"
             "</configuration>\n",
             k_crlf);
    return st_end(&t);
}

b32 scaffold_is_offline_nuget_config(String text) {
    if (text.len >= 3 && (u8)text.data[0] == 0xEF && (u8)text.data[1] == 0xBB && (u8)text.data[2] == 0xBF) {
        text = str_skip(text, 3);
    }
    // The template, compared without its carriage returns.
    char buffer[512];
    Arena arena;
    arena_init(&arena, buffer, sizeof(buffer), "nuget config");
    String expected = scaffold_nuget_config_text(&arena);
    u32 j = 0;
    for (u32 i = 0; i < expected.len; ++i) {
        if (expected.data[i] == '\r') continue;
        while (j < text.len && text.data[j] == '\r') ++j;
        if (j >= text.len || text.data[j] != expected.data[i]) return 0;
        ++j;
    }
    while (j < text.len && text.data[j] == '\r') ++j;
    return expected.len && j == text.len;
}

// ---------------------------------------------------------------------------
// Adding a project to a .sln.

static String scaffold_newline(String text) {
    return str_find(text, STR("\r\n"), 0) != INVALID_INDEX ? k_crlf : STR("\n");
}

struct SlnLine {
    u32    start;
    u32    next;      // start of the next line
    String trimmed;
};

static b32 sln_next_line(String text, u32* at, SlnLine* line) {
    if (*at >= text.len) return 0;
    u32 start = *at;
    u32 end = start;
    while (end < text.len && text.data[end] != '\n') ++end;
    line->start = start;
    line->next = end < text.len ? end + 1 : end;
    line->trimmed = str_trim(str_make(text.data + start, end - start));
    *at = line->next;
    return 1;
}

// The project configuration a solution configuration builds: Debug for
// Debug-like names, else Release, on a platform the new project has.
static void sln_project_config(String solution_config, u32 kind, String* configuration, String* platform) {
    u32 bar = str_find_char(solution_config, '|', 0);
    String name = bar == INVALID_INDEX ? solution_config : str_prefix(solution_config, bar);
    String solution_platform = bar == INVALID_INDEX ? str_make("", 0) : str_trim(str_skip(solution_config, bar + 1));
    b32 debug = 0;
    for (u32 i = 0; i + 5 <= name.len && !debug; ++i) debug = str_eq_nocase(str_make(name.data + i, 5), STR("debug"));
    *configuration = debug ? STR("Debug") : STR("Release");
    if (kind == SCAFFOLD_CSHARP_PROJECT) {
        *platform = STR("Any CPU");
    } else if (str_eq_nocase(solution_platform, STR("x86")) || str_eq_nocase(solution_platform, STR("Win32"))) {
        *platform = STR("Win32");
    } else {
        *platform = STR("x64");
    }
}

static void sln_config_lines(ScaffoldText* t, const char* guid, const String* configs, u32 count, u32 kind,
                             String nl) {
    for (u32 i = 0; i < count; ++i) {
        String configuration = str_make("", 0);
        String platform = str_make("", 0);
        sln_project_config(configs[i], kind, &configuration, &platform);
        static const char* const suffixes[] = { ".ActiveCfg = ", ".Build.0 = " };
        for (u32 s = 0; s < ARRAY_COUNT(suffixes); ++s) {
            st_cstr(t, "\t\t");
            st_cstr(t, guid);
            st_cstr(t, ".");
            st_put(t, configs[i]);
            st_cstr(t, suffixes[s]);
            st_put(t, configuration);
            st_cstr(t, "|");
            st_put(t, platform);
            st_put(t, nl);
        }
    }
}

struct ScaffoldInsert {
    u32    at;
    String text;
};

b32 scaffold_add_to_sln(Arena* arena, String text, String name, String relative_path, u32 kind, ScaffoldGuid guid,
                        String* out, const char** error) {
    *out = str_make("", 0);
    *error = 0;
    if (kind != SCAFFOLD_CPP_PROJECT && kind != SCAFFOLD_CSHARP_PROJECT) {
        *error = "only C++ and C# projects can be added";
        return 0;
    }
    if (str_find(text, STR("Microsoft Visual Studio Solution File"), 0) == INVALID_INDEX) {
        *error = "it is not a Visual Studio solution file";
        return 0;
    }
    String nl = scaffold_newline(text);
    // Where the Global section and its configuration sections are.
    u32 global = INVALID_INDEX, after_global = INVALID_INDEX, end_global = INVALID_INDEX;
    u32 configs_end = INVALID_INDEX, after_configs = INVALID_INDEX, project_configs_end = INVALID_INDEX;
    String configs[SCAFFOLD_MAX_CONFIGS];
    u32 config_count = 0;
    u32 section = 0;   // 1: solution configurations, 2: project configurations, 3: another
    SlnLine line;
    memset(&line, 0, sizeof(line));
    u32 at = 0;
    while (sln_next_line(text, &at, &line)) {
        if (global == INVALID_INDEX) {
            if (str_eq_nocase(line.trimmed, STR("Global"))) {
                global = line.start;
                after_global = line.next;
            }
            continue;
        }
        if (str_eq_nocase(line.trimmed, STR("EndGlobal"))) {
            end_global = line.start;
            break;
        }
        if (str_starts_with_nocase(line.trimmed, STR("GlobalSection("))) {
            section = str_starts_with_nocase(line.trimmed, STR("GlobalSection(SolutionConfigurationPlatforms)")) ? 1u
                      : str_starts_with_nocase(line.trimmed, STR("GlobalSection(ProjectConfigurationPlatforms)")) ? 2u
                                                                                                                  : 3u;
            continue;
        }
        if (str_eq_nocase(line.trimmed, STR("EndGlobalSection"))) {
            if (section == 1 && configs_end == INVALID_INDEX) {
                configs_end = line.start;
                after_configs = line.next;
            } else if (section == 2 && project_configs_end == INVALID_INDEX) {
                project_configs_end = line.start;
            }
            section = 0;
            continue;
        }
        if (section == 1 && configs_end == INVALID_INDEX && config_count < SCAFFOLD_MAX_CONFIGS) {
            u32 eq = str_find_char(line.trimmed, '=', 0);
            String key = str_trim(eq == INVALID_INDEX ? line.trimmed : str_prefix(line.trimmed, eq));
            if (key.len) configs[config_count++] = key;
        }
    }
    if (global != INVALID_INDEX && end_global == INVALID_INDEX) {
        *error = "its Global section has no EndGlobal";
        return 0;
    }

    // A solution without configurations gets the ones Visual Studio gives
    // the first project of its kind.
    static const String cpp_defaults[] = { STR("Debug|x64"), STR("Debug|x86"), STR("Release|x64"), STR("Release|x86") };
    static const String csharp_defaults[] = { STR("Debug|Any CPU"), STR("Release|Any CPU") };
    b32 defaults = config_count == 0;
    if (defaults) {
        const String* list = kind == SCAFFOLD_CPP_PROJECT ? cpp_defaults : csharp_defaults;
        config_count = kind == SCAFFOLD_CPP_PROJECT ? ARRAY_COUNT(cpp_defaults) : ARRAY_COUNT(csharp_defaults);
        for (u32 i = 0; i < config_count; ++i) configs[i] = list[i];
    }

    char guid_text[39];
    scaffold_guid_format(guid, 1, 1, guid_text);
    ScaffoldText t;

    // The pieces to insert, built first.
    st_begin(&t, arena);
    st_cstr(&t, "Project(\"");
    st_cstr(&t, kind == SCAFFOLD_CPP_PROJECT ? SCAFFOLD_CPP_TYPE_GUID : SCAFFOLD_CSHARP_TYPE_GUID);
    st_cstr(&t, "\") = \"");
    st_put(&t, name);
    st_cstr(&t, "\", \"");
    st_put(&t, relative_path);
    st_cstr(&t, "\", \"");
    st_cstr(&t, guid_text);
    st_cstr(&t, "\"");
    st_put(&t, nl);
    st_cstr(&t, "EndProject");
    st_put(&t, nl);
    String project = st_end(&t);

    st_begin(&t, arena);
    for (u32 i = 0; defaults && i < config_count; ++i) {
        st_cstr(&t, "\t\t");
        st_put(&t, configs[i]);
        st_cstr(&t, " = ");
        st_put(&t, configs[i]);
        st_put(&t, nl);
    }
    String solution_lines = st_end(&t);

    st_begin(&t, arena);
    sln_config_lines(&t, guid_text, configs, config_count, kind, nl);
    String project_lines = st_end(&t);

    st_begin(&t, arena);
    st_cstr(&t, "\tGlobalSection(SolutionConfigurationPlatforms) = preSolution");
    st_put(&t, nl);
    st_put(&t, solution_lines);
    st_cstr(&t, "\tEndGlobalSection");
    st_put(&t, nl);
    String solution_section = st_end(&t);

    st_begin(&t, arena);
    st_cstr(&t, "\tGlobalSection(ProjectConfigurationPlatforms) = postSolution");
    st_put(&t, nl);
    st_put(&t, project_lines);
    st_cstr(&t, "\tEndGlobalSection");
    st_put(&t, nl);
    String project_section = st_end(&t);

    if (!project.len || !project_lines.len || !solution_section.len || !project_section.len ||
        (defaults && !solution_lines.len)) {
        *error = "there is not enough memory";
        return 0;
    }

    // Where they go, in text order.
    ScaffoldInsert inserts[4];
    u32 insert_count = 0;
    b32 no_global = global == INVALID_INDEX;
    if (!no_global) {
        inserts[insert_count++] = { global, project };
        if (configs_end == INVALID_INDEX) {
            inserts[insert_count++] = { after_global, solution_section };
        } else if (defaults) {
            inserts[insert_count++] = { configs_end, solution_lines };
        }
        if (project_configs_end != INVALID_INDEX) {
            inserts[insert_count++] = { project_configs_end, project_lines };
        } else {
            inserts[insert_count++] = { configs_end != INVALID_INDEX ? after_configs : after_global, project_section };
        }
        // Stable: equal offsets keep the order above.
        for (u32 i = 1; i < insert_count; ++i) {
            for (u32 j = i; j > 0 && inserts[j - 1].at > inserts[j].at; --j) {
                ScaffoldInsert swap = inserts[j];
                inserts[j] = inserts[j - 1];
                inserts[j - 1] = swap;
            }
        }
    }

    st_begin(&t, arena);
    u32 copied = 0;
    for (u32 i = 0; i < insert_count; ++i) {
        st_put(&t, str_make(text.data + copied, inserts[i].at - copied));
        st_put(&t, inserts[i].text);
        copied = inserts[i].at;
    }
    st_put(&t, str_skip(text, copied));
    if (no_global) {
        if (text.len && text.data[text.len - 1] != '\n') st_put(&t, nl);
        st_put(&t, project);
        st_cstr(&t, "Global");
        st_put(&t, nl);
        st_put(&t, solution_section);
        st_put(&t, project_section);
        st_cstr(&t, "EndGlobal");
        st_put(&t, nl);
    }
    *out = st_end(&t);
    if (!out->len) {
        *error = "there is not enough memory";
        return 0;
    }
    return 1;
}

// ---------------------------------------------------------------------------
// Adding a project to a .slnx.

b32 scaffold_add_to_slnx(Arena* arena, String text, String relative_path, u32 kind, ScaffoldGuid guid, String* out,
                         const char** error) {
    *out = str_make("", 0);
    *error = 0;
    if (kind != SCAFFOLD_CPP_PROJECT && kind != SCAFFOLD_CSHARP_PROJECT) {
        *error = "only C++ and C# projects can be added";
        return 0;
    }
    String nl = scaffold_newline(text);
    // The root element's start tag.
    u32 open = INVALID_INDEX;
    for (u32 at = 0; (at = str_find(text, STR("<Solution"), at)) != INVALID_INDEX; ++at) {
        u32 after = at + 9;
        if (after < text.len && (char_is_space(text.data[after]) || text.data[after] == '>' || text.data[after] == '/')) {
            open = at;
            break;
        }
    }
    u32 tag_end = INVALID_INDEX;
    char quote = 0;
    for (u32 i = open == INVALID_INDEX ? text.len : open + 9; i < text.len; ++i) {
        char c = text.data[i];
        if (quote) {
            if (c == quote) quote = 0;
        } else if (c == '"' || c == '\'') {
            quote = c;
        } else if (c == '>') {
            tag_end = i;
            break;
        }
    }
    if (tag_end == INVALID_INDEX) {
        *error = "it has no <Solution> element";
        return 0;
    }
    b32 self_closing = text.data[tag_end - 1] == '/';
    u32 close = INVALID_INDEX;
    for (u32 at = tag_end; !self_closing && (at = str_find(text, STR("</Solution"), at)) != INVALID_INDEX; ++at) {
        close = at;
    }
    if (!self_closing && close == INVALID_INDEX) {
        *error = "its <Solution> element is not closed";
        return 0;
    }

    char guid_text[39];
    scaffold_guid_format(guid, 0, 0, guid_text);
    // C++ projects build for x64 and x86 (Win32), which a solution without
    // configurations would not offer.
    b32 platforms = kind == SCAFFOLD_CPP_PROJECT && str_find(text, STR("<Configurations"), 0) == INVALID_INDEX;
    ScaffoldText t;
    st_begin(&t, arena);
    if (platforms) {
        st_cstr(&t, "  <Configurations>");
        st_put(&t, nl);
        st_cstr(&t, "    <Platform Name=\"x64\" />");
        st_put(&t, nl);
        st_cstr(&t, "    <Platform Name=\"x86\" />");
        st_put(&t, nl);
        st_cstr(&t, "  </Configurations>");
        st_put(&t, nl);
    }
    String configurations = platforms ? st_end(&t) : str_make("", 0);

    st_begin(&t, arena);
    st_cstr(&t, "  <Project Path=\"");
    st_xml(&t, relative_path);
    if (kind == SCAFFOLD_CPP_PROJECT) {
        st_cstr(&t, "\" Id=\"");
        st_cstr(&t, guid_text);
    }
    st_cstr(&t, "\" />");
    st_put(&t, nl);
    String project = st_end(&t);
    if (!project.len || (platforms && !configurations.len)) {
        *error = "there is not enough memory";
        return 0;
    }

    st_begin(&t, arena);
    if (self_closing) {
        // <Solution /> becomes <Solution> ... </Solution>.
        u32 slash = tag_end - 1;
        while (slash > open + 9 && char_is_space(text.data[slash - 1])) --slash;
        st_put(&t, str_prefix(text, slash));
        st_cstr(&t, ">");
        st_put(&t, nl);
        st_put(&t, configurations);
        st_put(&t, project);
        st_cstr(&t, "</Solution>");
        st_put(&t, str_skip(text, tag_end + 1));
    } else {
        // The configurations come first, the project last.
        st_put(&t, str_prefix(text, tag_end + 1));
        if (platforms) {
            st_put(&t, nl);
            st_put(&t, str_prefix(configurations, configurations.len - nl.len));
        }
        // On a line of its own, before the closing tag's line.
        u32 line_start = close;
        while (line_start > tag_end + 1 && (text.data[line_start - 1] == ' ' || text.data[line_start - 1] == '\t')) {
            --line_start;
        }
        b32 own_line = text.data[line_start - 1] == '\n';
        u32 at = own_line ? line_start : close;
        st_put(&t, str_make(text.data + tag_end + 1, at - (tag_end + 1)));
        if (!own_line) st_put(&t, nl);
        st_put(&t, project);
        st_put(&t, str_skip(text, at));
    }
    *out = st_end(&t);
    if (!out->len) {
        *error = "there is not enough memory";
        return 0;
    }
    return 1;
}

// ---------------------------------------------------------------------------
// Adding an item to a project.

static b32 scaffold_exists(Arena* scratch, String path);

String scaffold_item_name(Arena* arena, String name, String extension) {
    if (path_extension(name).len) return name;
    ScaffoldText t;
    st_begin(&t, arena);
    st_put(&t, name);
    st_put(&t, extension);
    return st_end(&t);
}

b32 scaffold_free_item_name(Arena* scratch, String folder, String stem, String extension, b32 numbered, char* out,
                            u32 capacity) {
    while (folder.len && char_is_sep(folder.data[folder.len - 1])) --folder.len;
    for (u32 number = numbered ? 1 : 0; number < 1000; ++number) {
        char digits[16] = "";
        if (number) snprintf(digits, sizeof(digits), "%u", number);
        int length = snprintf(out, capacity, "%.*s%s%.*s", (int)stem.len, stem.data, digits, (int)extension.len,
                              extension.data);
        if (length <= 0 || (u32)length >= capacity) return 0;
        ArenaMark mark = arena_mark(scratch);
        String path = str_concat3(scratch, folder, STR(PATH_SEP_STR), str_make(out, (u32)length));
        b32 taken = !path.len || scaffold_exists(scratch, path);
        arena_restore(mark);
        if (!taken) return 1;
    }
    return 0;
}

static b32 scaffold_extension_in(String extension, const char* const* list, u32 count) {
    for (u32 i = 0; i < count; ++i) {
        if (str_eq_nocase(extension, str_cstr(list[i]))) return 1;
    }
    return 0;
}

const char* scaffold_item_type(u32 project_kind, String file_name) {
    String extension = path_extension(file_name);
    if (project_kind == SCAFFOLD_CPP_PROJECT) {
        static const char* const sources[] = { ".c", ".cc", ".cpp", ".cxx", ".c++", ".cppm", ".ixx" };
        static const char* const headers[] = { ".h", ".hh", ".hpp", ".hxx", ".h++", ".hm", ".inl", ".inc", ".ipp" };
        if (scaffold_extension_in(extension, sources, ARRAY_COUNT(sources))) return "ClCompile";
        if (scaffold_extension_in(extension, headers, ARRAY_COUNT(headers))) return "ClInclude";
        return "None";
    }
    if (project_kind == SCAFFOLD_CSHARP_PROJECT && str_eq_nocase(extension, STR(".cs"))) return "Compile";
    return "None";
}

const char* scaffold_item_filter(String item_type) {
    if (item_type == STR("ClCompile")) return "Source Files";
    if (item_type == STR("ClInclude")) return "Header Files";
    return "";
}

b32 scaffold_is_sdk_project(String text) {
    XmlParser parser;
    xml_init(&parser, text);
    XmlToken token;
    memset(&token, 0, sizeof(token));
    String raw = str_make("", 0);
    while (xml_next(&parser, &token)) {
        if (token.kind != XML_TOKEN_OPEN) continue;
        String name = xml_local_name(token.name);
        if (token.depth == 1) {
            if (name != STR("Project")) return 0;
            if (xml_attr(token.attrs, STR("Sdk"), &raw)) return 1;
            continue;
        }
        if (token.depth == 2 && name == STR("Sdk")) return 1;
        if (token.depth == 2 && name == STR("Import") && xml_attr(token.attrs, STR("Sdk"), &raw)) return 1;
        xml_skip_element(&parser, &token);
    }
    return 0;
}

// Whether a .filters file declares the filter `name` (<Filter Include="name">).
static b32 scaffold_has_filter(Arena* arena, String text, String name) {
    XmlParser parser;
    xml_init(&parser, text);
    XmlToken token;
    memset(&token, 0, sizeof(token));
    String raw = str_make("", 0);
    while (xml_next(&parser, &token)) {
        if (token.kind != XML_TOKEN_OPEN || token.depth != 3 || xml_local_name(token.name) != STR("Filter")) continue;
        if (xml_attr(token.attrs, STR("Include"), &raw) && str_eq_nocase(xml_decode(arena, raw), name)) return 1;
    }
    return 0;
}

// Whether a project's items include `include` (an item of any type in an
// <ItemGroup>; the path compares ignoring case and separators).
static b32 scaffold_project_lists(Arena* arena, String text, String include) {
    XmlParser parser;
    xml_init(&parser, text);
    XmlToken token;
    memset(&token, 0, sizeof(token));
    String raw = str_make("", 0);
    b32 items = 0;
    while (xml_next(&parser, &token)) {
        if (token.kind == XML_TOKEN_CLOSE && token.depth == 2) items = 0;
        if (token.kind != XML_TOKEN_OPEN) continue;
        if (token.depth == 2) items = xml_local_name(token.name) == STR("ItemGroup");
        if (token.depth == 3 && items && xml_attr(token.attrs, STR("Include"), &raw) &&
            path_eq(xml_decode(arena, raw), include)) {
            return 1;
        }
    }
    return 0;
}

// An item specification escaped for MSBuild (%XX for the characters that
// separate or expand) and then for an XML attribute.
static void st_item_spec(ScaffoldText* t, String s) {
    static const char hex[] = "0123456789ABCDEF";
    u32 start = 0;
    for (u32 i = 0; i < s.len; ++i) {
        char c = s.data[i];
        if (c != '%' && c != ';' && c != '$' && c != '@' && c != '\'') continue;
        st_xml(t, str_make(s.data + start, i - start));
        char escaped[3] = { '%', hex[(u8)c >> 4], hex[(u8)c & 15] };
        st_put(t, str_make(escaped, 3));
        start = i + 1;
    }
    st_xml(t, str_skip(s, start));
}

// Where a new line of text goes before the tag starting at `at`: the start of
// its line when only spaces come before it there.
static u32 scaffold_line_start(String text, u32 at, b32* own_line) {
    u32 start = at;
    while (start > 0 && (text.data[start - 1] == ' ' || text.data[start - 1] == '\t')) --start;
    *own_line = start == 0 || text.data[start - 1] == '\n';
    return *own_line ? start : at;
}

// Where a new top-level element of a project's text goes: before the import
// of the language's targets, where Visual Studio keeps its items and item
// definitions, or else last in <Project>. *own_line says whether that place
// starts a line. Returns 0 (and why in *error) when the text is not a project
// this can edit.
static b32 scaffold_insert_point(String text, u32* at, b32* own_line, const char** error) {
    XmlParser parser;
    xml_init(&parser, text);
    XmlToken token;
    memset(&token, 0, sizeof(token));
    String raw = str_make("", 0);
    b32 root = 0;
    u32 targets = INVALID_INDEX;
    u32 close = INVALID_INDEX;
    while (xml_next(&parser, &token)) {
        String name = xml_local_name(token.name);
        if (token.kind == XML_TOKEN_CLOSE && token.depth == 1) {
            u32 pos = (u32)(token.name.data - text.data);
            if (pos >= 2 && text.data[pos - 2] == '<' && text.data[pos - 1] == '/') close = pos - 2;
            continue;
        }
        if (token.kind != XML_TOKEN_OPEN) continue;
        if (token.depth == 1) {
            root = name == STR("Project");
            if (!root) break;
            continue;
        }
        if (token.depth == 2 && targets == INVALID_INDEX && name == STR("Import") &&
            xml_attr(token.attrs, STR("Project"), &raw) &&
            (str_find(raw, STR("Microsoft.Cpp.targets"), 0) != INVALID_INDEX ||
             str_find(raw, STR("Microsoft.CSharp.targets"), 0) != INVALID_INDEX)) {
            u32 pos = (u32)(token.name.data - text.data);
            if (pos >= 1 && text.data[pos - 1] == '<') targets = pos - 1;
        }
        xml_skip_element(&parser, &token);
    }
    if (!root || parser.error || close == INVALID_INDEX) {
        *error = "it is not an MSBuild project file this can edit";
        return 0;
    }
    *at = scaffold_line_start(text, targets != INVALID_INDEX ? targets : close, own_line);
    return 1;
}

// Adds <item_type Include="include" attribute="attribute_value"> with a
// <child>child_value</child> element (each left out when empty) in a new
// <ItemGroup>.
static b32 scaffold_add_element(Arena* arena, String text, String item_type, String include, const char* attribute,
                                String attribute_value, const char* child, String child_value, String* out,
                                const char** error) {
    *out = str_make("", 0);
    *error = 0;
    if (!item_type.len || !include.len) {
        *error = "the item has no name";
        return 0;
    }
    u32 at = 0;
    b32 own_line = 0;
    if (!scaffold_insert_point(text, &at, &own_line, error)) return 0;
    String nl = scaffold_newline(text);

    ScaffoldText t;
    st_begin(&t, arena);
    st_put(&t, str_prefix(text, at));
    if (!own_line) st_put(&t, nl);
    st_cstr(&t, "  <ItemGroup>");
    st_put(&t, nl);
    st_cstr(&t, "    <");
    st_put(&t, item_type);
    st_cstr(&t, " Include=\"");
    st_item_spec(&t, include);
    st_cstr(&t, "\"");
    if (attribute_value.len) {
        st_cstr(&t, " ");
        st_cstr(&t, attribute);
        st_cstr(&t, "=\"");
        st_item_spec(&t, attribute_value);
        st_cstr(&t, "\"");
    }
    if (child_value.len) {
        st_cstr(&t, ">");
        st_put(&t, nl);
        st_cstr(&t, "      <");
        st_cstr(&t, child);
        st_cstr(&t, ">");
        st_item_spec(&t, child_value);
        st_cstr(&t, "</");
        st_cstr(&t, child);
        st_cstr(&t, ">");
        st_put(&t, nl);
        st_cstr(&t, "    </");
        st_put(&t, item_type);
        st_cstr(&t, ">");
    } else {
        st_cstr(&t, " />");
    }
    st_put(&t, nl);
    st_cstr(&t, "  </ItemGroup>");
    st_put(&t, nl);
    if (!own_line) st_cstr(&t, "  ");
    st_put(&t, str_skip(text, at));
    *out = st_end(&t);
    if (!out->len) {
        *error = "there is not enough memory";
        return 0;
    }
    return 1;
}

b32 scaffold_add_item(Arena* arena, String text, String item_type, String include, String filter, String* out,
                      const char** error) {
    if (!include.len) {
        *out = str_make("", 0);
        *error = "the file has no name";
        return 0;
    }
    return scaffold_add_element(arena, text, item_type, include, "", str_make("", 0), "Filter", filter, out, error);
}

// ---------------------------------------------------------------------------
// References.

static b32 scaffold_digit(char c) {
    return c >= '0' && c <= '9';
}

static b32 scaffold_alnum(char c) {
    return scaffold_digit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

const char* scaffold_check_package(String id) {
    if (!id.len) return "Enter the name of a package.";
    if (id.len > 100) return "The package name is too long.";
    for (u32 i = 0; i < id.len; ++i) {
        char c = id.data[i];
        if (!scaffold_alnum(c) && c != '.' && c != '_' && c != '-') {
            return "Package names can only have letters, digits, periods, hyphens and underscores.";
        }
    }
    char first = id.data[0], last = id.data[id.len - 1];
    if (first == '.' || first == '-' || last == '.' || last == '-') {
        return "Package names cannot start or end with a period or a hyphen.";
    }
    return 0;
}

const char* scaffold_check_package_version(String version) {
    if (version.len > 64) return "The version is too long.";
    // 1.2.3, 1.2.3-beta.1, 1.*, *, [1.0,2.0), (,1.0]
    for (u32 i = 0; i < version.len; ++i) {
        char c = version.data[i];
        if (!scaffold_alnum(c) && (c == 0 || !strchr(".-+*[](), ", c))) {
            return "Enter a version such as 1.2.3, a range such as [1.0,2.0), or leave it empty for the latest.";
        }
    }
    String v = str_trim(version);
    if (!v.len) return 0;
    if (v.data[0] == '[' || v.data[0] == '(') {
        char close = v.data[v.len - 1];
        if (v.len < 3 || (close != ']' && close != ')')) return "A version range ends with ] or ).";
        return 0;
    }
    if (!scaffold_digit(v.data[0]) && v.data[0] != '*') return "A version starts with a digit, such as 1.2.3.";
    return 0;
}

const char* scaffold_check_assembly(String path) {
    if (!path.len) return "Enter the path of an assembly (.dll).";
    if (!path_is_absolute(path)) return "The path must be a full path, such as C:\\Libraries\\Example.dll.";
    for (u32 i = 0; i < path.len; ++i) {
        u8 c = (u8)path.data[i];
        if (c < 32 || c == 127 || (c < 128 && strchr("<>\"|?*", (char)c))) {
            return "The path cannot contain control characters or any of these: < > \" | ? *";
        }
    }
    if (!str_eq_nocase(path_extension(path), STR(".dll"))) return "An assembly reference names a .dll file.";
    if (!path_stem(path).len) return "Enter the path of an assembly (.dll).";
    return 0;
}

b32 scaffold_add_reference(Arena* arena, String text, u32 kind, String name, String value, String* out,
                           const char** error) {
    if (kind == SCAFFOLD_PACKAGE_REFERENCE) {
        return scaffold_add_element(arena, text, STR("PackageReference"), name, "Version", value, "",
                                    str_make("", 0), out, error);
    }
    if (kind == SCAFFOLD_ASSEMBLY_REFERENCE) {
        return scaffold_add_element(arena, text, STR("Reference"), name, "", str_make("", 0), "HintPath", value, out,
                                    error);
    }
    if (kind == SCAFFOLD_PROJECT_REFERENCE) {
        return scaffold_add_element(arena, text, STR("ProjectReference"), name, "", str_make("", 0), "Project", value,
                                    out, error);
    }
    *out = str_make("", 0);
    *error = "it is not a kind of reference";
    return 0;
}

static b32 scaffold_reference_matches(String item_type, String include, String name);

b32 scaffold_has_reference(Arena* arena, String text, u32 kind, String name) {
    String type = kind == SCAFFOLD_PACKAGE_REFERENCE   ? STR("PackageReference")
                  : kind == SCAFFOLD_PROJECT_REFERENCE ? STR("ProjectReference")
                                                       : STR("Reference");
    XmlParser parser;
    xml_init(&parser, text);
    XmlToken token;
    memset(&token, 0, sizeof(token));
    String raw = str_make("", 0);
    b32 items = 0;
    while (xml_next(&parser, &token)) {
        if (token.kind == XML_TOKEN_CLOSE && token.depth == 2) items = 0;
        if (token.kind != XML_TOKEN_OPEN) continue;
        if (token.depth == 2) items = xml_local_name(token.name) == STR("ItemGroup");
        if (token.depth != 3 || !items || xml_local_name(token.name) != type) continue;
        if (!xml_attr(token.attrs, STR("Include"), &raw)) continue;
        // A project is the same one only by its path: two projects may
        // share a file name in different folders.
        String include = xml_decode(arena, raw);
        if (kind == SCAFFOLD_PROJECT_REFERENCE ? path_eq(str_trim(include), str_trim(name))
                                               : scaffold_reference_matches(type, include, name)) {
            return 1;
        }
    }
    return 0;
}

String scaffold_project_guid(Arena* arena, String text) {
    XmlParser parser;
    xml_init(&parser, text);
    XmlToken token;
    memset(&token, 0, sizeof(token));
    b32 properties = 0;
    b32 guid = 0;
    while (xml_next(&parser, &token)) {
        if (token.kind == XML_TOKEN_CLOSE) {
            if (token.depth == 2) properties = 0;
            if (token.depth == 3) guid = 0;
            continue;
        }
        if (token.kind == XML_TOKEN_OPEN) {
            if (token.depth == 1 && xml_local_name(token.name) != STR("Project")) break;
            if (token.depth == 2) properties = xml_local_name(token.name) == STR("PropertyGroup");
            if (token.depth == 3) guid = properties && xml_local_name(token.name) == STR("ProjectGuid");
            continue;
        }
        if (token.kind != XML_TOKEN_TEXT || !guid) continue;
        // {XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX}, braces optional.
        String value = str_trim(token.text);
        if (value.len == 38 && value.data[0] == '{' && value.data[37] == '}') value = str_make(value.data + 1, 36);
        if (value.len != 36) return str_make("", 0);
        char out[38];
        out[0] = '{';
        for (u32 i = 0; i < 36; ++i) {
            char c = value.data[i];
            b32 dash = i == 8 || i == 13 || i == 18 || i == 23;
            if (dash ? c != '-' : !(scaffold_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
                return str_make("", 0);
            }
            out[i + 1] = (c >= 'A' && c <= 'F') ? (char)(c - 'A' + 'a') : c;
        }
        out[37] = '}';
        return str_copy(arena, str_make(out, 38));
    }
    return str_make("", 0);
}

// Whether the Include of a reference item of `item_type` names `name`: a
// package by its id, an assembly by its name (up to the first comma), a
// project by its path or else its file name (ignoring case).
static b32 scaffold_reference_matches(String item_type, String include, String name) {
    include = str_trim(include);
    if (item_type == STR("Reference")) {
        u32 comma = str_find_char(include, ',', 0);
        if (comma != INVALID_INDEX) include = str_trim(str_prefix(include, comma));
        return str_eq_nocase(include, name);
    }
    if (item_type == STR("ProjectReference")) {
        return path_eq(include, name) || str_eq_nocase(path_file_name(include), path_file_name(name));
    }
    return str_eq_nocase(include, name);
}

static b32 scaffold_blank(String text, u32 start, u32 end) {
    for (u32 i = start; i < end; ++i) {
        if (!char_is_space(text.data[i])) return 0;
    }
    return 1;
}

// Widens [*start, *end) to its whole lines when nothing but spaces shares
// them, so removing it leaves no blank line behind.
static void scaffold_widen_to_lines(String text, u32* start, u32* end) {
    u32 a = *start;
    while (a > 0 && (text.data[a - 1] == ' ' || text.data[a - 1] == '\t')) --a;
    if (a > 0 && text.data[a - 1] != '\n') return;
    u32 b = *end;
    while (b < text.len && (text.data[b] == ' ' || text.data[b] == '\t')) ++b;
    if (b < text.len && text.data[b] == '\r') ++b;
    if (b < text.len && text.data[b] != '\n') return;
    if (b < text.len) ++b;
    *start = a;
    *end = b;
}

b32 scaffold_remove_reference(Arena* arena, String text, String item_type, String name, String* out,
                              const char** error) {
    *out = str_make("", 0);
    *error = 0;
    name = str_trim(name);
    if (!item_type.len || !name.len) {
        *error = "the reference has no name";
        return 0;
    }
    XmlParser parser;
    xml_init(&parser, text);
    XmlToken token;
    memset(&token, 0, sizeof(token));
    String raw = str_make("", 0);
    b32 root = 0;
    b32 shared = 0;              // the matching item lists other items too
    b32 found = 0;
    u32 remove_start = 0, remove_end = 0;
    // The <ItemGroup> being read: where it starts, where its content starts
    // and how many elements it has.
    b32 group = 0;
    u32 group_start = 0, group_inner = 0, group_children = 0;
    b32 group_has_match = 0;
    while (!found && xml_next(&parser, &token)) {
        u32 at = token.name.data ? (u32)(token.name.data - text.data) : 0;
        if (token.kind == XML_TOKEN_CLOSE && token.depth == 2 && group) {
            group = 0;
            if (!group_has_match) continue;
            found = 1;
            // An <ItemGroup> left without items (nothing but spaces in it)
            // goes too, as Visual Studio removes it.
            u32 close = at >= 2 ? at - 2 : at;
            if (group_children == 1 && scaffold_blank(text, group_inner, remove_start) &&
                scaffold_blank(text, remove_end, close)) {
                remove_start = group_start;
                remove_end = (u32)(parser.at - text.data);
            }
            continue;
        }
        if (token.kind != XML_TOKEN_OPEN) continue;
        String element = xml_local_name(token.name);
        if (token.depth == 1) {
            root = element == STR("Project");
            if (!root) break;
            continue;
        }
        if (token.depth == 2) {
            group = element == STR("ItemGroup") && !token.self_closing && at >= 1;
            if (!group) {
                xml_skip_element(&parser, &token);
                continue;
            }
            group_start = at - 1;
            group_inner = (u32)(parser.at - text.data);
            group_children = 0;
            group_has_match = 0;
            continue;
        }
        if (token.depth != 3 || !group || at < 1) {
            xml_skip_element(&parser, &token);
            continue;
        }
        ++group_children;
        b32 match = !group_has_match && element == item_type && xml_attr(token.attrs, STR("Include"), &raw);
        if (match) {
            String include = xml_decode(arena, raw);
            match = 0;
            String list = include;
            String piece;
            u32 pieces = 0;
            while (str_next_token(&list, ';', &piece)) {
                if (!str_trim(piece).len) continue;
                ++pieces;
                if (scaffold_reference_matches(item_type, piece, name)) match = 1;
            }
            if (match && pieces > 1) {
                shared = 1;
                match = 0;
            }
        }
        u32 start = at - 1;
        xml_skip_element(&parser, &token);
        if (match) {
            group_has_match = 1;
            remove_start = start;
            remove_end = (u32)(parser.at - text.data);
        }
    }
    if (!root || parser.error) {
        *error = "it is not an MSBuild project file this can edit";
        return 0;
    }
    if (!found) {
        *error = shared ? "the reference is listed together with others in one item; edit the project file to remove it"
                        : "the project file does not list it (it may come from an imported file)";
        return 0;
    }
    scaffold_widen_to_lines(text, &remove_start, &remove_end);
    ScaffoldText t;
    st_begin(&t, arena);
    st_put(&t, str_prefix(text, remove_start));
    st_put(&t, str_skip(text, remove_end));
    *out = st_end(&t);
    if (!out->len && text.len > remove_end - remove_start) {
        *error = "there is not enough memory";
        return 0;
    }
    return 1;
}

// ---------------------------------------------------------------------------
// Include directories of project references.

#define SCAFFOLD_INHERITED_INCLUDES "%(AdditionalIncludeDirectories)"

// `s` escaped for MSBuild the way st_item_spec escapes it, without the XML
// escaping (for comparing with decoded text). Built in `arena`.
static String scaffold_msbuild_escape(Arena* arena, String s) {
    static const char hex[] = "0123456789ABCDEF";
    ScaffoldText t;
    st_begin(&t, arena);
    u32 start = 0;
    for (u32 i = 0; i < s.len; ++i) {
        char c = s.data[i];
        if (c != '%' && c != ';' && c != '$' && c != '@' && c != '\'') continue;
        st_put(&t, str_make(s.data + start, i - start));
        char escaped[3] = { '%', hex[(u8)c >> 4], hex[(u8)c & 15] };
        st_put(&t, str_make(escaped, 3));
        start = i + 1;
    }
    st_put(&t, str_skip(s, start));
    return st_end(&t);
}

// Whether one entry of an AdditionalIncludeDirectories list names `dir`
// (MSBuild-escaped): ignoring case, the separator and a trailing one.
static b32 scaffold_include_entry_is(String entry, String dir) {
    entry = str_trim(entry);
    while (entry.len > 1 && (entry.data[entry.len - 1] == '\\' || entry.data[entry.len - 1] == '/')) --entry.len;
    while (dir.len > 1 && (dir.data[dir.len - 1] == '\\' || dir.data[dir.len - 1] == '/')) --dir.len;
    return entry.len && path_eq(entry, dir);
}

String scaffold_include_directory(Arena* arena, String project_reference) {
    String dir = path_directory(str_trim(project_reference));
    if (!dir.len) return str_cstr(".");
    return str_copy(arena, dir);
}

b32 scaffold_lists_include_directory(Arena* arena, String text, String dir) {
    String escaped = scaffold_msbuild_escape(arena, dir);
    if (!escaped.len) return 0;
    XmlParser parser;
    xml_init(&parser, text);
    XmlToken token;
    memset(&token, 0, sizeof(token));
    b32 definitions = 0, compile = 0, includes = 0;
    while (xml_next(&parser, &token)) {
        if (token.kind == XML_TOKEN_CLOSE) {
            if (token.depth == 2) definitions = 0;
            if (token.depth == 3) compile = 0;
            if (token.depth == 4) includes = 0;
            continue;
        }
        if (token.kind == XML_TOKEN_OPEN) {
            String name = xml_local_name(token.name);
            if (token.depth == 1 && name != STR("Project")) return 0;
            if (token.depth == 2) definitions = name == STR("ItemDefinitionGroup");
            if (token.depth == 3) compile = definitions && name == STR("ClCompile");
            if (token.depth == 4) includes = compile && name == STR("AdditionalIncludeDirectories");
            continue;
        }
        if (token.kind != XML_TOKEN_TEXT || !includes) continue;
        String list = xml_decode(arena, token.text);
        String piece = str_make("", 0);
        while (str_next_token(&list, ';', &piece)) {
            if (scaffold_include_entry_is(piece, escaped)) return 1;
        }
    }
    return 0;
}

b32 scaffold_add_include_directory(Arena* arena, String text, String dir, String* out, const char** error) {
    *out = str_make("", 0);
    *error = 0;
    dir = str_trim(dir);
    if (!dir.len) {
        *error = "the include directory is empty";
        return 0;
    }
    u32 at = 0;
    b32 own_line = 0;
    if (!scaffold_insert_point(text, &at, &own_line, error)) return 0;
    if (scaffold_lists_include_directory(arena, text, dir)) {
        *out = text;
        return 1;
    }
    String nl = scaffold_newline(text);
    ScaffoldText t;
    st_begin(&t, arena);
    st_put(&t, str_prefix(text, at));
    if (!own_line) st_put(&t, nl);
    st_cstr(&t, "  <ItemDefinitionGroup>");
    st_put(&t, nl);
    st_cstr(&t, "    <ClCompile>");
    st_put(&t, nl);
    st_cstr(&t, "      <AdditionalIncludeDirectories>");
    st_item_spec(&t, dir);
    st_cstr(&t, ";" SCAFFOLD_INHERITED_INCLUDES "</AdditionalIncludeDirectories>");
    st_put(&t, nl);
    st_cstr(&t, "    </ClCompile>");
    st_put(&t, nl);
    st_cstr(&t, "  </ItemDefinitionGroup>");
    st_put(&t, nl);
    if (!own_line) st_cstr(&t, "  ");
    st_put(&t, str_skip(text, at));
    *out = st_end(&t);
    if (!out->len) {
        *error = "there is not enough memory";
        return 0;
    }
    return 1;
}

b32 scaffold_remove_include_directory(Arena* arena, String text, String dir, String* out, const char** error) {
    *out = str_make("", 0);
    *error = 0;
    String escaped = scaffold_msbuild_escape(arena, str_trim(dir));
    if (!escaped.len) {
        *error = dir.len ? "there is not enough memory" : "the include directory is empty";
        return 0;
    }
    XmlParser parser;
    xml_init(&parser, text);
    XmlToken token;
    memset(&token, 0, sizeof(token));
    b32 root = 0;
    b32 found = 0;
    u32 remove_start = 0, remove_end = 0;
    // The unconditional <ItemDefinitionGroup> being read and what it holds:
    // it matches when it has one <ClCompile> holding one
    // <AdditionalIncludeDirectories> of `dir` and the inherited ones.
    b32 group = 0;
    u32 group_start = 0;
    u32 compiles = 0, settings = 0;
    b32 shape = 0, in_setting = 0;
    String value = str_make("", 0);
    while (!found && xml_next(&parser, &token)) {
        u32 pos = token.name.data ? (u32)(token.name.data - text.data) : 0;
        if (token.kind == XML_TOKEN_TEXT) {
            if (group && in_setting) value = token.text;
            continue;
        }
        if (token.kind == XML_TOKEN_CLOSE) {
            if (token.depth == 4) in_setting = 0;
            if (token.depth != 2 || !group) continue;
            group = 0;
            if (!shape || compiles != 1 || settings != 1) continue;
            String list = xml_decode(arena, value);
            String first = str_make("", 0), second = str_make("", 0), rest = str_make("", 0);
            b32 two = str_next_token(&list, ';', &first) && str_next_token(&list, ';', &second) &&
                      !str_next_token(&list, ';', &rest);
            if (two && scaffold_include_entry_is(first, escaped) &&
                str_trim(second) == STR(SCAFFOLD_INHERITED_INCLUDES)) {
                found = 1;
                remove_start = group_start;
                remove_end = (u32)(parser.at - text.data);
            }
            continue;
        }
        if (token.kind != XML_TOKEN_OPEN) continue;
        String name = xml_local_name(token.name);
        if (token.depth == 1) {
            root = name == STR("Project");
            if (!root) break;
            continue;
        }
        if (token.depth == 2) {
            group = name == STR("ItemDefinitionGroup") && !token.self_closing && !str_trim(token.attrs).len && pos >= 1;
            if (!group) {
                xml_skip_element(&parser, &token);
                continue;
            }
            group_start = pos - 1;
            compiles = settings = 0;
            shape = 1;
            value = str_make("", 0);
            continue;
        }
        if (!group) {
            xml_skip_element(&parser, &token);
            continue;
        }
        if (token.depth == 3) {
            ++compiles;
            if (name != STR("ClCompile") || str_trim(token.attrs).len) shape = 0;
        } else if (token.depth == 4) {
            ++settings;
            if (name != STR("AdditionalIncludeDirectories") || str_trim(token.attrs).len) shape = 0;
            in_setting = !token.self_closing;
        } else {
            shape = 0;
            xml_skip_element(&parser, &token);
        }
    }
    if (!root || parser.error) {
        *error = "it is not an MSBuild project file this can edit";
        return 0;
    }
    if (!found) {
        // Edited by hand or never written here: left as it is.
        *out = text;
        return 1;
    }
    scaffold_widen_to_lines(text, &remove_start, &remove_end);
    ScaffoldText t;
    st_begin(&t, arena);
    st_put(&t, str_prefix(text, remove_start));
    st_put(&t, str_skip(text, remove_end));
    *out = st_end(&t);
    if (!out->len && text.len > remove_end - remove_start) {
        *error = "there is not enough memory";
        return 0;
    }
    return 1;
}

// Whether a project's text has a ProjectReference to a project in `dir`
// (as written, relative to the project).
static b32 scaffold_references_directory(Arena* arena, String text, String dir) {
    XmlParser parser;
    xml_init(&parser, text);
    XmlToken token;
    memset(&token, 0, sizeof(token));
    String raw = str_make("", 0);
    b32 items = 0;
    while (xml_next(&parser, &token)) {
        if (token.kind == XML_TOKEN_CLOSE && token.depth == 2) items = 0;
        if (token.kind != XML_TOKEN_OPEN) continue;
        if (token.depth == 2) items = xml_local_name(token.name) == STR("ItemGroup");
        if (token.depth != 3 || !items || xml_local_name(token.name) != STR("ProjectReference")) continue;
        if (!xml_attr(token.attrs, STR("Include"), &raw)) continue;
        String list = xml_decode(arena, raw);
        String piece = str_make("", 0);
        while (str_next_token(&list, ';', &piece)) {
            if (str_trim(piece).len && scaffold_include_entry_is(scaffold_include_directory(arena, piece), dir)) {
                return 1;
            }
        }
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Disk.

static void scaffold_error(char* error, u32 capacity, const char* first, String path, const char* last) {
    if (!error || !capacity) return;
    snprintf(error, capacity, "%s%.*s%s", first, (int)MIN(path.len, 4096u), path.data, last);
}

// Creates `dir` and every missing directory above it.
static b32 scaffold_make_directories(Arena* scratch, String dir) {
    if (!dir.len) return 0;
    if (platform_directory_exists(scratch, dir)) return 1;
    for (u32 i = 1; i < dir.len; ++i) {
        // Roots ("C:", "\\server\share") cannot be created; only the last
        // result counts.
        if (char_is_sep(dir.data[i]) && !char_is_sep(dir.data[i - 1])) {
            platform_create_directory(scratch, str_prefix(dir, i), 0);
        }
    }
    return platform_create_directory(scratch, dir, 0);
}

// Writes a file that does not exist yet (deleted again when writing fails).
static b32 scaffold_write_new(Arena* scratch, String path, String bom, String text) {
    PlatformFile file;
    memset(&file, 0, sizeof(file));
    if (!platform_file_create(scratch, path, &file)) return 0;
    b32 ok = platform_file_write(&file, bom.data, bom.len) && platform_file_write(&file, text.data, text.len);
    platform_file_close(&file);
    if (!ok) platform_delete_file(scratch, path);
    return ok;
}

static b32 scaffold_exists(Arena* scratch, String path) {
    return platform_file_exists(scratch, path) || platform_directory_exists(scratch, path);
}

static b32 scaffold_create_solution(Arena* arena, Arena* scratch, String path, u64 seed, char* error,
                                    u32 capacity) {
    if (scaffold_exists(scratch, path)) {
        scaffold_error(error, capacity, "", path, " already exists.");
        return 0;
    }
    String dir = path_directory(path);
    if (!scaffold_make_directories(scratch, dir)) {
        scaffold_error(error, capacity, "Unable to create the folder ", dir, ".");
        return 0;
    }
    b32 slnx = str_eq_nocase(path_extension(path), STR(".slnx"));
    String text = scaffold_solution_text(arena, slnx, scaffold_guid(seed));
    if (!text.len) {
        scaffold_error(error, capacity, "Not enough memory to create ", path, ".");
        return 0;
    }
    if (!scaffold_write_new(scratch, path, str_make("", 0), text)) {
        scaffold_error(error, capacity, "Unable to write ", path, ".");
        return 0;
    }
    return 1;
}

// Reads a solution or project file to edit it, decoded to UTF-8. *bom says
// whether it is written back with a UTF-8 byte order mark: it keeps one
// (Visual Studio writes one) and UTF-16 is written back as UTF-8 with one.
static b32 scaffold_read_text(Arena* arena, Arena* scratch, String path, const char* what, String* text, b32* bom,
                              char* error, u32 capacity) {
    String raw = str_make("", 0);
    if (!platform_read_file(arena, scratch, path, &raw)) {
        scaffold_error(error, capacity, what, path, ".");
        return 0;
    }
    const u8* bytes = (const u8*)raw.data;
    *bom = (raw.len >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF) ||
           (raw.len >= 2 && ((bytes[0] == 0xFF && bytes[1] == 0xFE) || (bytes[0] == 0xFE && bytes[1] == 0xFF)));
    *text = text_decode_to_utf8(arena, raw);
    if (!text->len && raw.len > 3) {
        scaffold_error(error, capacity, "Not enough memory to read ", path, ".");
        return 0;
    }
    return 1;
}

// The NuGet.Config a new C# project gets in its folder, unless the folder
// has one (NuGet accepts these spellings).
static String scaffold_nuget_config_path(Arena* arena, Arena* scratch, String project_path) {
    static const String names[] = { STR("NuGet.Config"), STR("nuget.config"), STR("NuGet.config") };
    String dir = path_directory(project_path);
    String first = str_make("", 0);
    for (u32 i = 0; i < ARRAY_COUNT(names); ++i) {
        String path = str_concat3(arena, dir, STR(PATH_SEP_STR), names[i]);
        if (!path.len || platform_file_exists(scratch, path)) return str_make("", 0);
        if (i == 0) first = path;
    }
    return first;
}

static b32 scaffold_create_project(Arena* arena, Arena* scratch, u32 kind, String solution_path, String project_path,
                                   u32 flags, u64 seed, char* error, u32 capacity) {
    String text = str_make("", 0);
    b32 bom = 0;
    if (!scaffold_read_text(arena, scratch, solution_path, "Unable to read the solution ", &text, &bom, error,
                            capacity)) {
        return 0;
    }
    String filters = kind == SCAFFOLD_CPP_PROJECT ? str_concat(arena, project_path, STR(".filters")) : str_make("", 0);
    b32 with_program = kind == SCAFFOLD_CSHARP_PROJECT && (flags & SCAFFOLD_PROGRAM);
    String program = with_program ? str_concat3(arena, path_directory(project_path), STR(PATH_SEP_STR),
                                                STR(SCAFFOLD_PROGRAM_FILE))
                                  : str_make("", 0);
    // A Windows application's <name>.cpp, like Visual Studio's template.
    b32 with_winmain = kind == SCAFFOLD_CPP_PROJECT && (flags & SCAFFOLD_WINDOWS_APP) &&
                       !(flags & SCAFFOLD_STATIC_LIBRARY);
    String winmain_name = with_winmain ? str_concat(arena, path_stem(project_path), STR(".cpp")) : str_make("", 0);
    if (with_winmain) {
        program = winmain_name.len ? str_concat3(arena, path_directory(project_path), STR(PATH_SEP_STR), winmain_name)
                                   : str_make("", 0);
    }
    if ((kind == SCAFFOLD_CPP_PROJECT && !filters.len) || ((with_program || with_winmain) && !program.len)) {
        scaffold_error(error, capacity, "Not enough memory to create ", project_path, ".");
        return 0;
    }
    if (scaffold_exists(scratch, project_path)) {
        scaffold_error(error, capacity, "", project_path, " already exists.");
        return 0;
    }
    if (filters.len && scaffold_exists(scratch, filters)) {
        scaffold_error(error, capacity, "", filters, " already exists.");
        return 0;
    }
    if (program.len && scaffold_exists(scratch, program)) {
        scaffold_error(error, capacity, "", program, " already exists.");
        return 0;
    }

    // The solution is edited before anything is written, so a solution that
    // cannot be edited leaves the disk as it was.
    b32 slnx = str_eq_nocase(path_extension(solution_path), STR(".slnx"));
    ScaffoldGuid guid = scaffold_guid(seed);
    String relative = scaffold_relative_path(arena, path_directory(solution_path), project_path, slnx ? '/' : '\\');
    String edited = str_make("", 0);
    const char* why = 0;
    b32 ok = relative.len != 0;
    if (ok && slnx) ok = scaffold_add_to_slnx(arena, text, relative, kind, guid, &edited, &why);
    else if (ok) ok = scaffold_add_to_sln(arena, text, path_stem(project_path), relative, kind, guid, &edited, &why);
    if (!ok) {
        char reason[256];
        snprintf(reason, sizeof(reason), ": %s.", why ? why : "there is not enough memory");
        scaffold_error(error, capacity, "Unable to add the project to ", solution_path, reason);
        return 0;
    }
    String project = kind == SCAFFOLD_CPP_PROJECT ? scaffold_vcxproj_text(arena, path_stem(project_path), guid, flags)
                                                  : scaffold_csproj_text(arena);
    String filters_text = kind == SCAFFOLD_CPP_PROJECT ? scaffold_filters_text(arena) : str_make("", 0);
    String program_text = with_winmain ? scaffold_winmain_text(arena, path_stem(project_path))
                          : program.len ? scaffold_program_text(arena)
                                        : str_make("", 0);
    if (with_winmain && project.len && filters_text.len) {
        // The project and its .filters list the file (Source Files).
        String listed = str_make("", 0);
        String filtered = str_make("", 0);
        const char* ignored = 0;
        b32 added = scaffold_add_item(arena, project, STR("ClCompile"), winmain_name, STR(""), &listed, &ignored) &&
                    scaffold_add_item(arena, filters_text, STR("ClCompile"), winmain_name,
                                      str_cstr(scaffold_item_filter(STR("ClCompile"))), &filtered, &ignored);
        project = added ? listed : str_make("", 0);
        filters_text = added ? filtered : str_make("", 0);
    }
    String saving = str_concat(arena, solution_path, STR(".jooballin-save"));
    if (!project.len || (filters.len && !filters_text.len) || (program.len && !program_text.len) || !saving.len) {
        scaffold_error(error, capacity, "Not enough memory to create ", project_path, ".");
        return 0;
    }

    String dir = path_directory(project_path);
    if (!scaffold_make_directories(scratch, dir)) {
        scaffold_error(error, capacity, "Unable to create the folder ", dir, ".");
        return 0;
    }
    String none = str_make("", 0);
    if (!scaffold_write_new(scratch, project_path, none, project)) {
        scaffold_error(error, capacity, "Unable to write ", project_path, ".");
        return 0;
    }
    if (filters.len && !scaffold_write_new(scratch, filters, none, filters_text)) {
        platform_delete_file(scratch, project_path);
        scaffold_error(error, capacity, "Unable to write ", filters, ".");
        return 0;
    }
    if (program.len && !scaffold_write_new(scratch, program, none, program_text)) {
        platform_delete_file(scratch, project_path);
        scaffold_error(error, capacity, "Unable to write ", program, ".");
        return 0;
    }
    // A C# project restores without package sources (it builds without
    // downloading anything). Writing it is best effort: the project builds
    // without it too.
    String nuget = kind == SCAFFOLD_CSHARP_PROJECT ? scaffold_nuget_config_path(arena, scratch, project_path)
                                                   : str_make("", 0);
    String nuget_text = nuget.len ? scaffold_nuget_config_text(arena) : str_make("", 0);
    b32 nuget_written = nuget_text.len && scaffold_write_new(scratch, nuget, none, nuget_text);
    // The solution is replaced in one step: a failure leaves the old one.
    ok = scaffold_write_new(scratch, saving, bom ? STR("\xEF\xBB\xBF") : none, edited) &&
         platform_replace_file(scratch, saving, solution_path);
    if (!ok) {
        platform_delete_file(scratch, saving);
        platform_delete_file(scratch, project_path);
        if (filters.len) platform_delete_file(scratch, filters);
        if (program.len) platform_delete_file(scratch, program);
        if (nuget_written) platform_delete_file(scratch, nuget);
        scaffold_error(error, capacity, "Unable to write the solution ", solution_path, ".");
        return 0;
    }
    return 1;
}

// Writes `text` over the file at `path` in one step, through
// <path>.jooballin-save: a failure leaves the old file.
static b32 scaffold_replace_text(Arena* arena, Arena* scratch, String path, b32 bom, String text) {
    String saving = str_concat(arena, path, STR(".jooballin-save"));
    if (!saving.len) return 0;
    b32 ok = scaffold_write_new(scratch, saving, bom ? STR("\xEF\xBB\xBF") : str_make("", 0), text) &&
             platform_replace_file(scratch, saving, path);
    if (!ok) platform_delete_file(scratch, saving);
    return ok;
}

static b32 scaffold_create_item_files(Arena* arena, Arena* scratch, String project_path, String item_path,
                                      char* error, u32 capacity) {
    String extension = path_extension(project_path);
    u32 kind = str_eq_nocase(extension, STR(".vcxproj"))  ? (u32)SCAFFOLD_CPP_PROJECT
               : str_eq_nocase(extension, STR(".csproj")) ? (u32)SCAFFOLD_CSHARP_PROJECT
                                                           : (u32)SCAFFOLD_NONE;
    if (kind == SCAFFOLD_NONE) {
        scaffold_error(error, capacity, "Only C++ and C# projects can have new files added: ", project_path, ".");
        return 0;
    }
    if (scaffold_exists(scratch, item_path)) {
        scaffold_error(error, capacity, "", item_path, " already exists.");
        return 0;
    }
    String project = str_make("", 0);
    b32 project_bom = 0;
    if (!scaffold_read_text(arena, scratch, project_path, "Unable to read the project ", &project, &project_bom, error,
                            capacity)) {
        return 0;
    }
    String filters_path = kind == SCAFFOLD_CPP_PROJECT ? str_concat(arena, project_path, STR(".filters"))
                                                       : str_make("", 0);
    b32 filters = filters_path.len && platform_file_exists(scratch, filters_path);
    String filters_text = str_make("", 0);
    b32 filters_bom = 0;
    if (filters && !scaffold_read_text(arena, scratch, filters_path, "Unable to read the filters ", &filters_text,
                                       &filters_bom, error, capacity)) {
        return 0;
    }

    // The project files are edited before anything is written, so a project
    // that cannot be edited leaves the disk as it was. An SDK-style C#
    // project includes every .cs file in its folders by itself.
    String type = str_cstr(scaffold_item_type(kind, path_file_name(item_path)));
    b32 listed = kind == SCAFFOLD_CPP_PROJECT || !scaffold_is_sdk_project(project);
    String include = scaffold_relative_path(arena, path_directory(project_path), item_path, '\\');
    if (include.len && scaffold_project_lists(arena, project, include)) {
        scaffold_error(error, capacity, "", item_path, " is already in the project.");
        return 0;
    }
    String edited = str_make("", 0);
    String edited_filters = str_make("", 0);
    const char* why = 0;
    b32 ok = include.len != 0;
    if (ok && listed) ok = scaffold_add_item(arena, project, type, include, str_make("", 0), &edited, &why);
    if (ok && filters) {
        // Under Visual Studio's filter for the kind of file, when the project has it.
        String filter = str_cstr(scaffold_item_filter(type));
        if (filter.len && !scaffold_has_filter(arena, filters_text, filter)) filter = str_make("", 0);
        ok = scaffold_add_item(arena, filters_text, type, include, filter, &edited_filters, &why);
    }
    if (!ok) {
        char reason[256];
        snprintf(reason, sizeof(reason), ": %s.", why ? why : "there is not enough memory");
        scaffold_error(error, capacity, "Unable to add the file to ", project_path, reason);
        return 0;
    }

    String dir = path_directory(item_path);
    if (!scaffold_make_directories(scratch, dir)) {
        scaffold_error(error, capacity, "Unable to create the folder ", dir, ".");
        return 0;
    }
    String none = str_make("", 0);
    if (!scaffold_write_new(scratch, item_path, none, none)) {
        scaffold_error(error, capacity, "Unable to write ", item_path, ".");
        return 0;
    }
    if (listed && !scaffold_replace_text(arena, scratch, project_path, project_bom, edited)) {
        platform_delete_file(scratch, item_path);
        scaffold_error(error, capacity, "Unable to write the project ", project_path, ".");
        return 0;
    }
    if (filters && !scaffold_replace_text(arena, scratch, filters_path, filters_bom, edited_filters)) {
        // The project goes back to what it was (best effort).
        if (listed) scaffold_replace_text(arena, scratch, project_path, project_bom, project);
        platform_delete_file(scratch, item_path);
        scaffold_error(error, capacity, "Unable to write the filters ", filters_path, ".");
        return 0;
    }
    return 1;
}

b32 scaffold_create_item(Arena* arena, Arena* scratch, String project_path, String item_path, char* error,
                         u32 error_capacity) {
    if (error && error_capacity) error[0] = 0;
    ArenaMark mark = arena_mark(arena);
    ArenaMark scratch_mark = arena_mark(scratch);
    b32 ok = scaffold_create_item_files(arena, scratch, project_path, item_path, error, error_capacity);
    arena_restore(scratch_mark);
    arena_restore(mark);
    return ok;
}

// The NuGet.Config in the project's folder that scaffold_create wrote (no
// package sources), or "" when the folder has none or another one.
static String scaffold_offline_nuget_config(Arena* arena, Arena* scratch, String project_path, b32* bom) {
    static const String names[] = { STR("NuGet.Config"), STR("nuget.config"), STR("NuGet.config") };
    String dir = path_directory(project_path);
    for (u32 i = 0; i < ARRAY_COUNT(names); ++i) {
        String path = str_concat3(arena, dir, STR(PATH_SEP_STR), names[i]);
        if (!path.len || !platform_file_exists(scratch, path)) continue;
        String raw = str_make("", 0);
        if (!platform_read_file(arena, scratch, path, &raw)) return str_make("", 0);
        *bom = raw.len >= 3 && (u8)raw.data[0] == 0xEF && (u8)raw.data[1] == 0xBB && (u8)raw.data[2] == 0xBF;
        return scaffold_is_offline_nuget_config(raw) ? path : str_make("", 0);
    }
    return str_make("", 0);
}

// At most this many projects are followed when looking for a cycle; a chain
// of references longer than that is refused rather than left unchecked.
#define SCAFFOLD_MAX_CYCLE_PROJECTS 4096

// Whether the project at `from` reaches the project at `to` through the
// ProjectReference items of the project files on disk, directly or through
// other projects (each file is read once). *full is set when the projects
// to follow do not fit, a project file that exists cannot be read into
// `scratch`, or `arena` is full: nothing can be said then.
// Includes with MSBuild properties ($(SolutionDir)...) are not followed.
static b32 scaffold_reaches(Arena* arena, Arena* scratch, String from, String to, b32* full) {
    *full = 0;
    String* paths = ARENA_PUSH_ARRAY(arena, String, SCAFFOLD_MAX_CYCLE_PROJECTS);
    if (!paths) {
        *full = 1;
        return 0;
    }
    u32 count = 0;
    paths[count++] = from;
    for (u32 next = 0; next < count; ++next) {
        ArenaMark scratch_mark = arena_mark(scratch);
        String text = str_make("", 0);
        // A project that is not there references nothing here (building
        // says so); one that is there but does not fit cannot be checked.
        String raw_text = str_make("", 0);
        b32 read = platform_read_file(scratch, scratch, paths[next], &raw_text);
        if (read) text = text_decode_to_utf8(scratch, raw_text);
        // (A file holding no more than a byte order mark decodes to nothing.)
        if (!read || (!text.len && raw_text.len > 3)) {
            // The room the file took is given back before the path is.
            arena_restore(scratch_mark);
            if (platform_file_exists(scratch, paths[next])) {
                *full = 1;
                return 0;
            }
            continue;
        }
        if (!text.len) {
            arena_restore(scratch_mark);
            continue;
        }
        String dir = path_directory(paths[next]);
        XmlParser parser;
        xml_init(&parser, text);
        XmlToken token;
        memset(&token, 0, sizeof(token));
        String raw = str_make("", 0);
        b32 items = 0;
        b32 found = 0;
        while (!found && !*full && xml_next(&parser, &token)) {
            if (token.kind == XML_TOKEN_CLOSE && token.depth == 2) items = 0;
            if (token.kind != XML_TOKEN_OPEN) continue;
            if (token.depth == 1 && xml_local_name(token.name) != STR("Project")) break;
            if (token.depth == 2) items = xml_local_name(token.name) == STR("ItemGroup");
            if (token.depth != 3 || !items || xml_local_name(token.name) != STR("ProjectReference")) continue;
            if (!xml_attr(token.attrs, STR("Include"), &raw)) continue;
            String list = xml_decode(scratch, raw);
            String piece = str_make("", 0);
            while (!found && !*full && str_next_token(&list, ';', &piece)) {
                piece = str_trim(piece);
                if (!piece.len || str_find(piece, STR("$("), 0) != INVALID_INDEX) continue;
                String path = path_is_absolute(piece) ? path_join_normalize(arena, piece, STR(""), PATH_SEP)
                                                      : path_join_normalize(arena, dir, piece, PATH_SEP);
                if (!path.len) {
                    *full = 1;
                    break;
                }
                if (path_eq(path, to)) {
                    found = 1;
                    break;
                }
                b32 seen = 0;
                for (u32 i = 0; i < count && !seen; ++i) seen = path_eq(paths[i], path);
                if (seen) continue;
                if (count == SCAFFOLD_MAX_CYCLE_PROJECTS) {
                    *full = 1;
                    break;
                }
                paths[count++] = path;
            }
        }
        arena_restore(scratch_mark);
        if (found) return 1;
        if (*full) return 0;
    }
    return 0;
}

// Adds the C++ project at `target` to the C++ project at `project_path` as
// a ProjectReference.
static b32 scaffold_create_project_reference(Arena* arena, Arena* scratch, String project_path, String target,
                                             char* error, u32 capacity) {
    target = str_trim(target);
    if (!str_eq_nocase(path_extension(project_path), STR(".vcxproj"))) {
        scaffold_error(error, capacity, "Only C++ projects can have project references added here: ", project_path,
                       ".");
        return 0;
    }
    if (!path_is_absolute(target) || !str_eq_nocase(path_extension(target), STR(".vcxproj"))) {
        scaffold_error(error, capacity, "A C++ project can only reference another C++ project (.vcxproj): ", target,
                       ".");
        return 0;
    }
    if (path_eq(target, project_path)) {
        scaffold_error(error, capacity, "A project cannot reference itself.", str_make("", 0), "");
        return 0;
    }
    String referenced = str_make("", 0);
    b32 referenced_bom = 0;
    if (!scaffold_read_text(arena, scratch, target, "Unable to read the project ", &referenced, &referenced_bom, error,
                            capacity)) {
        return 0;
    }
    String project = str_make("", 0);
    b32 project_bom = 0;
    if (!scaffold_read_text(arena, scratch, project_path, "Unable to read the project ", &project, &project_bom, error,
                            capacity)) {
        return 0;
    }
    // Visual Studio writes the path relative to the project and the GUID
    // the referenced project declares (left out when it declares none).
    String include = scaffold_relative_path(arena, path_directory(project_path), target, '\\');
    String guid = scaffold_project_guid(arena, referenced);
    if (!include.len) {
        scaffold_error(error, capacity, "Not enough memory to add the reference to ", project_path, ".");
        return 0;
    }
    if (scaffold_has_reference(arena, project, SCAFFOLD_PROJECT_REFERENCE, include)) {
        scaffold_error(error, capacity, "The project already references ", path_stem(target), ".");
        return 0;
    }
    // Like Visual Studio, a reference that would make a cycle is refused,
    // and so is one that cannot be checked.
    b32 full = 0;
    if (scaffold_reaches(arena, scratch, target, project_path, &full)) {
        scaffold_error(error, capacity, "", path_stem(target),
                       " already builds on this project: the reference would make a cycle.");
        return 0;
    }
    if (full) {
        scaffold_error(error, capacity, "Not enough memory to check the references of ", target, " for a cycle.");
        return 0;
    }
    String edited = str_make("", 0);
    const char* why = 0;
    // The referenced project's folder becomes an include directory, so its
    // headers can be included by name.
    String referenced_edit = str_make("", 0);
    b32 added = scaffold_add_reference(arena, project, SCAFFOLD_PROJECT_REFERENCE, include, guid, &referenced_edit,
                                       &why);
    if (added) {
        added = scaffold_add_include_directory(arena, referenced_edit, scaffold_include_directory(arena, include),
                                               &edited, &why);
    }
    if (!added) {
        char reason[256];
        snprintf(reason, sizeof(reason), ": %s.", why ? why : "there is not enough memory");
        scaffold_error(error, capacity, "Unable to add the reference to ", project_path, reason);
        return 0;
    }
    if (!scaffold_replace_text(arena, scratch, project_path, project_bom, edited)) {
        scaffold_error(error, capacity, "Unable to write the project ", project_path, ".");
        return 0;
    }
    return 1;
}

static b32 scaffold_create_reference_files(Arena* arena, Arena* scratch, String project_path, u32 kind, String name,
                                           String version, char* error, u32 capacity) {
    if (kind == SCAFFOLD_PROJECT_REFERENCE) {
        return scaffold_create_project_reference(arena, scratch, project_path, name, error, capacity);
    }
    if (!str_eq_nocase(path_extension(project_path), STR(".csproj"))) {
        scaffold_error(error, capacity, "Only C# projects can have references added: ", project_path, ".");
        return 0;
    }
    name = str_trim(name);
    version = str_trim(version);
    const char* why = kind == SCAFFOLD_PACKAGE_REFERENCE    ? scaffold_check_package(name)
                      : kind == SCAFFOLD_ASSEMBLY_REFERENCE ? scaffold_check_assembly(name)
                                                            : "Nothing to add.";
    if (!why && kind == SCAFFOLD_PACKAGE_REFERENCE) why = scaffold_check_package_version(version);
    if (why) {
        scaffold_error(error, capacity, why, str_make("", 0), "");
        return 0;
    }
    if (kind == SCAFFOLD_ASSEMBLY_REFERENCE && !platform_file_exists(scratch, name)) {
        scaffold_error(error, capacity, "", name, " does not exist.");
        return 0;
    }
    String project = str_make("", 0);
    b32 project_bom = 0;
    if (!scaffold_read_text(arena, scratch, project_path, "Unable to read the project ", &project, &project_bom, error,
                            capacity)) {
        return 0;
    }
    // A package is referenced by its id, an assembly by its file's name with
    // a HintPath relative to the project, as Visual Studio writes them.
    String include = kind == SCAFFOLD_PACKAGE_REFERENCE ? name : path_stem(name);
    String value = kind == SCAFFOLD_PACKAGE_REFERENCE
                       ? (version.len ? version : STR(SCAFFOLD_PACKAGE_LATEST))
                       : scaffold_relative_path(arena, path_directory(project_path), name, '\\');
    if (scaffold_has_reference(arena, project, kind, include)) {
        scaffold_error(error, capacity, "The project already references ", include, ".");
        return 0;
    }
    String edited = str_make("", 0);
    why = 0;
    if (!value.len || !scaffold_add_reference(arena, project, kind, include, value, &edited, &why)) {
        char reason[256];
        snprintf(reason, sizeof(reason), ": %s.", why ? why : "there is not enough memory");
        scaffold_error(error, capacity, "Unable to add the reference to ", project_path, reason);
        return 0;
    }
    // A package needs a source: the NuGet.Config written with the project
    // (it has none) gets nuget.org. Another NuGet.Config is the user's.
    b32 nuget_bom = 0;
    String nuget = kind == SCAFFOLD_PACKAGE_REFERENCE ? scaffold_offline_nuget_config(arena, scratch, project_path,
                                                                                      &nuget_bom)
                                                      : str_make("", 0);
    String online = nuget.len ? scaffold_nuget_online_text(arena) : str_make("", 0);
    if (nuget.len && !online.len) {
        scaffold_error(error, capacity, "Not enough memory to add the reference to ", project_path, ".");
        return 0;
    }
    if (!scaffold_replace_text(arena, scratch, project_path, project_bom, edited)) {
        scaffold_error(error, capacity, "Unable to write the project ", project_path, ".");
        return 0;
    }
    if (nuget.len && !scaffold_replace_text(arena, scratch, nuget, nuget_bom, online)) {
        // The project goes back to what it was (best effort).
        scaffold_replace_text(arena, scratch, project_path, project_bom, project);
        scaffold_error(error, capacity, "Unable to write ", nuget, ".");
        return 0;
    }
    return 1;
}

b32 scaffold_create_reference(Arena* arena, Arena* scratch, String project_path, u32 kind, String name,
                              String version, char* error, u32 error_capacity) {
    if (error && error_capacity) error[0] = 0;
    ArenaMark mark = arena_mark(arena);
    ArenaMark scratch_mark = arena_mark(scratch);
    b32 ok = scaffold_create_reference_files(arena, scratch, project_path, kind, name, version, error,
                                             error_capacity);
    arena_restore(scratch_mark);
    arena_restore(mark);
    return ok;
}

// Removes the project reference `name` from a C++ project's text, and the
// include directory it added unless another project reference in the same
// folder still needs it.
static b32 scaffold_remove_cpp_project_reference(Arena* arena, String text, String name, String* out,
                                                 const char** error) {
    String unreferenced = str_make("", 0);
    if (!scaffold_remove_reference(arena, text, STR("ProjectReference"), name, &unreferenced, error)) return 0;
    String dir = scaffold_include_directory(arena, name);
    String escaped = scaffold_msbuild_escape(arena, dir);
    if (!dir.len || !escaped.len) {
        *out = str_make("", 0);
        *error = "there is not enough memory";
        return 0;
    }
    if (scaffold_references_directory(arena, unreferenced, escaped)) {
        *out = unreferenced;
        return 1;
    }
    return scaffold_remove_include_directory(arena, unreferenced, dir, out, error);
}

b32 scaffold_delete_reference(Arena* arena, Arena* scratch, String project_path, String item_type, String name,
                              char* error, u32 error_capacity) {
    if (error && error_capacity) error[0] = 0;
    ArenaMark mark = arena_mark(arena);
    ArenaMark scratch_mark = arena_mark(scratch);
    String project = str_make("", 0);
    b32 bom = 0;
    b32 ok = scaffold_read_text(arena, scratch, project_path, "Unable to read the project ", &project, &bom, error,
                                error_capacity);
    String edited = str_make("", 0);
    const char* why = 0;
    b32 cpp_project_reference = item_type == STR("ProjectReference") &&
                                str_eq_nocase(path_extension(project_path), STR(".vcxproj"));
    b32 removed = ok && (cpp_project_reference
                             ? scaffold_remove_cpp_project_reference(arena, project, name, &edited, &why)
                             : scaffold_remove_reference(arena, project, item_type, name, &edited, &why));
    if (ok && !removed) {
        char reason[256];
        snprintf(reason, sizeof(reason), " from %.*s: %s.", (int)MIN(path_file_name(project_path).len, 200u),
                 path_file_name(project_path).data, why ? why : "there is not enough memory");
        scaffold_error(error, error_capacity, "Unable to remove ", str_trim(name), reason);
        ok = 0;
    }
    if (ok && !scaffold_replace_text(arena, scratch, project_path, bom, edited)) {
        scaffold_error(error, error_capacity, "Unable to write the project ", project_path, ".");
        ok = 0;
    }
    arena_restore(scratch_mark);
    arena_restore(mark);
    return ok;
}

b32 scaffold_create(Arena* arena, Arena* scratch, u32 kind, String solution_path, String project_path, u32 flags,
                    u64 seed, char* error, u32 error_capacity) {
    if (error && error_capacity) error[0] = 0;
    ArenaMark mark = arena_mark(arena);
    ArenaMark scratch_mark = arena_mark(scratch);
    b32 ok = 0;
    if (kind == SCAFFOLD_SOLUTION) {
        ok = scaffold_create_solution(arena, scratch, solution_path, seed, error, error_capacity);
    } else if (kind == SCAFFOLD_CPP_PROJECT || kind == SCAFFOLD_CSHARP_PROJECT) {
        ok = scaffold_create_project(arena, scratch, kind, solution_path, project_path, flags, seed, error,
                                     error_capacity);
    } else {
        scaffold_error(error, error_capacity, "Nothing to create.", str_make("", 0), "");
    }
    arena_restore(scratch_mark);
    arena_restore(mark);
    return ok;
}

// ---------------------------------------------------------------------------
// Renaming.

const char* scaffold_check_file_name(String name) {
    if (!name.len) return "Enter a name.";
    if (name.len > SCAFFOLD_FILE_NAME_MAX) return "The name is too long.";
    for (u32 i = 0; i < name.len; ++i) {
        u8 c = (u8)name.data[i];
        if (c < 32 || c == 127) return "File names cannot contain control characters.";
        if (c < 128 && strchr("/\\:*?\"<>|", (char)c)) {
            return "File names cannot contain any of these characters: / \\ : * ? \" < > |";
        }
    }
    if (name == STR(".") || name == STR("..")) return "The name is not a file name.";
    if (name.data[0] == ' ') return "File names cannot start with a space.";
    char last = name.data[name.len - 1];
    if (last == ' ' || last == '.') return "File names cannot end with a space or a period.";
    u32 dot = str_find_char(name, '.', 0);
    String stem = dot == INVALID_INDEX ? name : str_prefix(name, dot);
    static const char* const reserved[] = { "CON", "PRN", "AUX", "NUL" };
    for (u32 i = 0; i < ARRAY_COUNT(reserved); ++i) {
        if (str_eq_nocase(stem, str_cstr(reserved[i]))) return "The name is reserved by Windows.";
    }
    if (stem.len == 4 && (str_starts_with_nocase(stem, STR("COM")) || str_starts_with_nocase(stem, STR("LPT"))) &&
        stem.data[3] >= '0' && stem.data[3] <= '9') {
        return "The name is reserved by Windows.";
    }
    return 0;
}

// One change of a text: [start, end) becomes `with`, escaped as `escape` says.
enum ScaffoldEscape {
    SCAFFOLD_ESCAPE_NONE = 0,
    SCAFFOLD_ESCAPE_XML,       // an XML attribute value
    SCAFFOLD_ESCAPE_ITEM,      // an MSBuild item specification in an XML attribute
};

struct ScaffoldEdit {
    u32    start;
    u32    end;
    String with;
    u32    escape;
};

#define SCAFFOLD_MAX_EDITS 256

struct ScaffoldEdits {
    ScaffoldEdit edits[SCAFFOLD_MAX_EDITS];
    u32          count;
    b32          full;
};

static void scaffold_edit(ScaffoldEdits* e, u32 start, u32 end, String with, u32 escape) {
    if (e->count >= SCAFFOLD_MAX_EDITS) {
        e->full = 1;
        return;
    }
    ScaffoldEdit* edit = &e->edits[e->count++];
    edit->start = start;
    edit->end = end;
    edit->with = with;
    edit->escape = escape;
}

// `text` with the edits (in order, not overlapping) applied, or empty when
// `arena` is full.
static String scaffold_apply_edits(Arena* arena, String text, const ScaffoldEdits* e) {
    ScaffoldText t;
    st_begin(&t, arena);
    u32 at = 0;
    for (u32 i = 0; i < e->count; ++i) {
        const ScaffoldEdit* edit = &e->edits[i];
        if (edit->start < at || edit->end < edit->start || edit->end > text.len) {
            t.failed = 1;
            break;
        }
        st_put(&t, str_make(text.data + at, edit->start - at));
        if (edit->escape == SCAFFOLD_ESCAPE_ITEM) st_item_spec(&t, edit->with);
        else if (edit->escape == SCAFFOLD_ESCAPE_XML) st_xml(&t, edit->with);
        else st_put(&t, edit->with);
        at = edit->end;
    }
    st_put(&t, str_skip(text, at));
    return st_end(&t);
}

// Where the file name of a path as written starts: after its last separator
// and after a property in front of it ("$(ProjectDir)a.cpp").
static u32 scaffold_name_start(String raw) {
    u32 start = 0;
    if (str_starts_with(raw, STR("$("))) {
        u32 close = str_find_char(raw, ')', 0);
        if (close != INVALID_INDEX) start = close + 1;
    }
    for (u32 i = start; i < raw.len; ++i) {
        if (char_is_sep(raw.data[i])) start = i + 1;
    }
    return start;
}

static b32 scaffold_hex(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

static u32 scaffold_hex_value(char c) {
    if (c >= '0' && c <= '9') return (u32)(c - '0');
    if (c >= 'a' && c <= 'f') return (u32)(c - 'a' + 10);
    return (u32)(c - 'A' + 10);
}

// An item specification without its MSBuild %XX escapes (built in `arena`
// when it has any).
static String scaffold_msbuild_unescape(Arena* arena, String s) {
    if (str_find_char(s, '%', 0) == INVALID_INDEX) return s;
    char* out = (char*)arena_push(arena, (u64)s.len + 1, 1);
    if (!out) return str_make("", 0);
    u32 len = 0;
    for (u32 i = 0; i < s.len; ++i) {
        if (s.data[i] == '%' && i + 2 < s.len && scaffold_hex(s.data[i + 1]) && scaffold_hex(s.data[i + 2])) {
            out[len++] = (char)((scaffold_hex_value(s.data[i + 1]) << 4) | scaffold_hex_value(s.data[i + 2]));
            i += 2;
        } else {
            out[len++] = s.data[i];
        }
    }
    out[len] = 0;
    return str_make(out, len);
}

// Whether `spec` (decoded) names the file at `path` from the folder `dir`.
static b32 scaffold_spec_names(Arena* arena, String dir, String spec, String path) {
    spec = str_trim(spec);
    static const char* const macros[] = {
        "$(MSBuildThisFileDirectory)", "$(MSBuildProjectDirectory)", "$(ProjectDir)",
    };
    for (u32 i = 0; i < ARRAY_COUNT(macros); ++i) {
        String macro = str_cstr(macros[i]);
        if (str_starts_with_nocase(spec, macro)) {
            spec = str_skip(spec, macro.len);
            while (spec.len && char_is_sep(spec.data[0])) spec = str_skip(spec, 1);
            break;
        }
    }
    if (!spec.len || str_contains_char(spec, '*') || str_contains_char(spec, '?') || str_contains_char(spec, '$') ||
        str_contains_char(spec, '@')) {
        return 0;
    }
    String full = path_is_absolute(spec) ? path_join_normalize(arena, spec, STR(""), PATH_SEP)
                                         : path_join_normalize(arena, dir, spec, PATH_SEP);
    return full.len && path_eq(full, path);
}

// The position of a slice of `text` in it, or INVALID_INDEX when it is not one.
static u32 scaffold_offset(String text, String slice) {
    if (slice.data < text.data || slice.data + slice.len > text.data + text.len) return INVALID_INDEX;
    return (u32)(slice.data - text.data);
}

b32 scaffold_rename_item(Arena* arena, String text, String project_dir, String old_path, String new_name,
                         String* out, u32* count, const char** error) {
    *out = str_make("", 0);
    *count = 0;
    *error = 0;
    if (!new_name.len || !old_path.len) {
        *error = "the file has no name";
        return 0;
    }
    ScaffoldEdits edits;
    edits.count = 0;
    edits.full = 0;
    ArenaMark mark = arena_mark(arena);
    String target = path_join_normalize(arena, old_path, STR(""), PATH_SEP);
    XmlParser parser;
    xml_init(&parser, text);
    XmlToken token;
    memset(&token, 0, sizeof(token));
    b32 root = 0;
    while (xml_next(&parser, &token)) {
        if (token.kind != XML_TOKEN_OPEN) continue;
        if (token.depth == 1) {
            root = xml_local_name(token.name) == STR("Project");
            if (!root) break;
            continue;
        }
        if (token.depth < 3) continue;
        String attrs = token.attrs;
        String name = str_make("", 0);
        String raw = str_make("", 0);
        while (xml_next_attr(&attrs, &name, &raw)) {
            if (name != STR("Include") && name != STR("Update") && name != STR("Remove")) continue;
            u32 base = scaffold_offset(text, raw);
            if (base == INVALID_INDEX) continue;
            // Each entry of a list on its own.
            u32 start = 0;
            while (start <= raw.len) {
                u32 end = str_find_char(raw, ';', start);
                if (end == INVALID_INDEX) end = raw.len;
                String piece = str_make(raw.data + start, end - start);
                // The entry without the spaces around it.
                u32 a = 0;
                while (a < piece.len && char_is_space(piece.data[a])) ++a;
                u32 b = piece.len;
                while (b > a && char_is_space(piece.data[b - 1])) --b;
                String entry = str_make(piece.data + a, b - a);
                ArenaMark inner = arena_mark(arena);
                String decoded = scaffold_msbuild_unescape(arena, xml_decode(arena, entry));
                b32 names = entry.len && scaffold_spec_names(arena, project_dir, decoded, target);
                arena_restore(inner);
                if (names) {
                    u32 name_at = base + start + a + scaffold_name_start(entry);
                    scaffold_edit(&edits, name_at, base + start + b, new_name, SCAFFOLD_ESCAPE_ITEM);
                }
                start = end + 1;
            }
        }
    }
    arena_restore(mark);
    if (!root || parser.error) {
        *error = "it is not an MSBuild project file this can edit";
        return 0;
    }
    if (edits.full) {
        *error = "it lists the file too many times";
        return 0;
    }
    if (!edits.count) {
        *out = text;
        return 1;
    }
    *out = scaffold_apply_edits(arena, text, &edits);
    if (!out->len) {
        *error = "there is not enough memory";
        return 0;
    }
    *count = edits.count;
    return 1;
}

// The quoted strings of a .sln Project line after its '=': the name and the
// path (positions in the line, without the quotes). Returns 0 when the line
// does not have them.
static b32 sln_project_fields(String line, u32* name_start, u32* name_end, u32* path_start, u32* path_end) {
    u32 equals = str_find(line, STR(") ="), 0);
    if (equals == INVALID_INDEX) return 0;
    u32 q[4] = { 0, 0, 0, 0 };
    u32 found = 0;
    for (u32 i = equals; i < line.len && found < 4; ++i) {
        if (line.data[i] == '"') q[found++] = i;
    }
    if (found < 4) return 0;
    *name_start = q[0] + 1;
    *name_end = q[1];
    *path_start = q[2] + 1;
    *path_end = q[3];
    return 1;
}

b32 scaffold_rename_in_solution(Arena* arena, String text, b32 slnx, String solution_dir, String old_path,
                                String new_name, String project_name, String* out, u32* count, const char** error) {
    *out = str_make("", 0);
    *count = 0;
    *error = 0;
    if (!new_name.len || !old_path.len) {
        *error = "the file has no name";
        return 0;
    }
    ScaffoldEdits edits;
    edits.count = 0;
    edits.full = 0;
    ArenaMark mark = arena_mark(arena);
    String target = path_join_normalize(arena, old_path, STR(""), PATH_SEP);
    b32 valid = 0;
    if (slnx) {
        XmlParser parser;
        xml_init(&parser, text);
        XmlToken token;
        memset(&token, 0, sizeof(token));
        while (xml_next(&parser, &token)) {
            if (token.kind != XML_TOKEN_OPEN) continue;
            String name = xml_local_name(token.name);
            if (token.depth == 1) {
                valid = name == STR("Solution");
                if (!valid) break;
                continue;
            }
            const char* attribute = name == STR("Project") || name == STR("File") ? "Path"
                                    : name == STR("BuildDependency")              ? "Project"
                                                                                  : 0;
            String raw = str_make("", 0);
            if (!attribute || !xml_attr(token.attrs, str_cstr(attribute), &raw)) continue;
            u32 base = scaffold_offset(text, raw);
            if (base == INVALID_INDEX) continue;
            ArenaMark inner = arena_mark(arena);
            String decoded = str_trim(xml_decode(arena, raw));
            b32 names = decoded.len && scaffold_spec_names(arena, solution_dir, decoded, target);
            arena_restore(inner);
            if (names) scaffold_edit(&edits, base + scaffold_name_start(raw), base + raw.len, new_name,
                                     SCAFFOLD_ESCAPE_XML);
        }
        valid = valid && !parser.error;
    } else {
        u32 at = 0;
        SlnLine line;
        memset(&line, 0, sizeof(line));
        b32 items = 0;
        while (sln_next_line(text, &at, &line)) {
            String t = line.trimmed;
            u32 base = scaffold_offset(text, t);
            if (base == INVALID_INDEX) continue;
            if (str_starts_with(t, STR("Microsoft Visual Studio Solution File"))) valid = 1;
            if (str_starts_with(t, STR("ProjectSection(SolutionItems)"))) {
                items = 1;
                continue;
            }
            if (str_starts_with(t, STR("EndProjectSection"))) {
                items = 0;
                continue;
            }
            u32 name_start = 0, name_end = 0, path_start = 0, path_end = 0;
            if (str_starts_with(t, STR("Project(\"")) &&
                sln_project_fields(t, &name_start, &name_end, &path_start, &path_end)) {
                String path = str_make(t.data + path_start, path_end - path_start);
                ArenaMark inner = arena_mark(arena);
                b32 names = scaffold_spec_names(arena, solution_dir, path, target);
                arena_restore(inner);
                if (!names) continue;
                if (project_name.len) {
                    scaffold_edit(&edits, base + name_start, base + name_end, project_name, SCAFFOLD_ESCAPE_NONE);
                }
                scaffold_edit(&edits, base + path_start + scaffold_name_start(path), base + path_end, new_name,
                              SCAFFOLD_ESCAPE_NONE);
                continue;
            }
            if (!items) continue;
            // "path = path"
            u32 equals = str_find(t, STR(" = "), 0);
            if (equals == INVALID_INDEX) continue;
            String left = str_trim(str_prefix(t, equals));
            String right = str_trim(str_skip(t, equals + 3));
            ArenaMark inner = arena_mark(arena);
            b32 names = left.len && scaffold_spec_names(arena, solution_dir, left, target);
            arena_restore(inner);
            if (!names) continue;
            u32 left_at = scaffold_offset(text, left);
            u32 right_at = scaffold_offset(text, right);
            scaffold_edit(&edits, left_at + scaffold_name_start(left), left_at + left.len, new_name,
                          SCAFFOLD_ESCAPE_NONE);
            if (right.len && path_eq(left, right)) {
                scaffold_edit(&edits, right_at + scaffold_name_start(right), right_at + right.len, new_name,
                              SCAFFOLD_ESCAPE_NONE);
            }
        }
    }
    arena_restore(mark);
    if (!valid) {
        *error = "it is not a solution file this can edit";
        return 0;
    }
    if (edits.full) {
        *error = "it lists the file too many times";
        return 0;
    }
    if (!edits.count) {
        *out = text;
        return 1;
    }
    *out = scaffold_apply_edits(arena, text, &edits);
    if (!out->len) {
        *error = "there is not enough memory";
        return 0;
    }
    *count = edits.count;
    return 1;
}

static b32 scaffold_is_project_file(String path) {
    return str_ends_with_nocase(path, STR("proj"));
}

u32 scaffold_solution_projects(Arena* arena, String text, b32 slnx, String solution_dir, String* out, u32 capacity) {
    u32 count = 0;
    if (slnx) {
        XmlParser parser;
        xml_init(&parser, text);
        XmlToken token;
        memset(&token, 0, sizeof(token));
        while (count < capacity && xml_next(&parser, &token)) {
            if (token.kind != XML_TOKEN_OPEN || xml_local_name(token.name) != STR("Project")) continue;
            String raw = str_make("", 0);
            if (!xml_attr(token.attrs, STR("Path"), &raw)) continue;
            String path = str_trim(xml_decode(arena, raw));
            if (!scaffold_is_project_file(path) || str_contains_char(path, '$')) continue;
            String full = path_join_normalize(arena, solution_dir, path, PATH_SEP);
            if (full.len) out[count++] = full;
        }
        return count;
    }
    u32 at = 0;
    SlnLine line;
    memset(&line, 0, sizeof(line));
    while (count < capacity && sln_next_line(text, &at, &line)) {
        String t = line.trimmed;
        u32 name_start = 0, name_end = 0, path_start = 0, path_end = 0;
        if (!str_starts_with(t, STR("Project(\"")) ||
            !sln_project_fields(t, &name_start, &name_end, &path_start, &path_end)) {
            continue;
        }
        String path = str_make(t.data + path_start, path_end - path_start);
        if (!scaffold_is_project_file(path) || str_contains_char(path, '$')) continue;
        String full = path_join_normalize(arena, solution_dir, path, PATH_SEP);
        if (full.len) out[count++] = full;
    }
    return count;
}

// A file written by scaffold_rename, with what it held before.
struct ScaffoldRewrite {
    String path;
    String before;
    String after;
    b32    bom;
};

// The most projects whose references a project's rename updates.
#define SCAFFOLD_RENAME_MAX_PROJECTS 4096

static b32 scaffold_rename_files(Arena* arena, Arena* scratch, String solution_path, String project_path,
                                 String old_path, String new_path, char* error, u32 capacity) {
    String new_name = path_file_name(new_path);
    const char* why = scaffold_check_file_name(new_name);
    char reason[512];
    if (why) {
        snprintf(reason, sizeof(reason), ": %s", why);
        scaffold_error(error, capacity, "Unable to rename ", old_path, reason);
        return 0;
    }
    if (!old_path.len || !path_eq(path_directory(old_path), path_directory(new_path))) {
        scaffold_error(error, capacity, "Unable to rename ", old_path, ": only the name can change.");
        return 0;
    }
    if (old_path == new_path) return 1;
    b32 project = project_path.len && path_eq(project_path, old_path);
    b32 item = project_path.len && !project;
    b32 folder = solution_path.len && char_is_sep(solution_path.data[solution_path.len - 1]);
    b32 edit_solution = !item && !folder && solution_path.len;
    if (project) {
        String extension = path_extension(old_path);
        if (!str_eq_nocase(extension, STR(".vcxproj")) && !str_eq_nocase(extension, STR(".csproj"))) {
            scaffold_error(error, capacity, "Only C++ and C# projects can be renamed: ", old_path, ".");
            return 0;
        }
        if (!str_eq_nocase(path_extension(new_path), extension)) {
            scaffold_error(error, capacity, "Unable to rename ", old_path, ": a project keeps its extension.");
            return 0;
        }
    }
    if (!platform_file_exists(scratch, old_path)) {
        scaffold_error(error, capacity, "", old_path, " does not exist.");
        return 0;
    }
    // A change of case alone names the same file.
    if (!path_eq(old_path, new_path) && scaffold_exists(scratch, new_path)) {
        scaffold_error(error, capacity, "", new_path, " already exists.");
        return 0;
    }

    // Every text is edited before anything is written.
    ScaffoldRewrite* rewrites = ARENA_PUSH_ARRAY(arena, ScaffoldRewrite, SCAFFOLD_RENAME_MAX_PROJECTS + 4);
    if (!rewrites) {
        scaffold_error(error, capacity, "Not enough memory to rename ", old_path, ".");
        return 0;
    }
    u32 rewrite_count = 0;
    if (item) {
        String filters = str_concat(arena, project_path, STR(".filters"));
        String paths[2] = { project_path, filters };
        for (u32 i = 0; i < 2; ++i) {
            if (i == 1 && (!filters.len || !platform_file_exists(scratch, filters))) continue;
            ScaffoldRewrite* r = &rewrites[rewrite_count];
            r->path = paths[i];
            if (!scaffold_read_text(arena, scratch, r->path, "Unable to read ", &r->before, &r->bom, error,
                                    capacity)) {
                return 0;
            }
            u32 count = 0;
            if (!scaffold_rename_item(arena, r->before, path_directory(project_path), old_path, new_name, &r->after,
                                      &count, &why)) {
                snprintf(reason, sizeof(reason), ": %s.", why ? why : "there is not enough memory");
                scaffold_error(error, capacity, "Unable to rename the file in ", r->path, reason);
                return 0;
            }
            if (count) ++rewrite_count;
        }
    }
    if (edit_solution) {
        ScaffoldRewrite* r = &rewrites[rewrite_count];
        r->path = solution_path;
        if (!scaffold_read_text(arena, scratch, solution_path, "Unable to read the solution ", &r->before, &r->bom,
                                error, capacity)) {
            return 0;
        }
        b32 slnx = str_eq_nocase(path_extension(solution_path), STR(".slnx"));
        String solution_dir = path_directory(solution_path);
        u32 count = 0;
        if (!scaffold_rename_in_solution(arena, r->before, slnx, solution_dir, old_path, new_name,
                                         project ? path_stem(new_name) : str_make("", 0), &r->after, &count, &why)) {
            snprintf(reason, sizeof(reason), ": %s.", why ? why : "there is not enough memory");
            scaffold_error(error, capacity, "Unable to rename the file in ", solution_path, reason);
            return 0;
        }
        if (project && !count) {
            scaffold_error(error, capacity, "Unable to rename ", old_path, ": the solution does not list it.");
            return 0;
        }
        String before = r->before;
        if (count) ++rewrite_count;
        if (project) {
            // The projects that reference this one get its new path.
            String* projects = ARENA_PUSH_ARRAY(arena, String, SCAFFOLD_RENAME_MAX_PROJECTS);
            u32 project_count = projects ? scaffold_solution_projects(arena, before, slnx, solution_dir, projects,
                                                                      SCAFFOLD_RENAME_MAX_PROJECTS)
                                         : 0;
            for (u32 p = 0; p < project_count; ++p) {
                if (path_eq(projects[p], old_path)) continue;
                ScaffoldRewrite* other = &rewrites[rewrite_count];
                ArenaMark mark = arena_mark(arena);
                other->path = projects[p];
                u32 references = 0;
                // A project that cannot be read or edited is not loaded either.
                char ignored[16];
                b32 edited = platform_file_exists(scratch, other->path) &&
                             scaffold_read_text(arena, scratch, other->path, "", &other->before, &other->bom,
                                                ignored, sizeof(ignored)) &&
                             scaffold_rename_item(arena, other->before, path_directory(other->path), old_path,
                                                  new_name, &other->after, &references, &why);
                if (edited && references) {
                    ++rewrite_count;
                } else {
                    arena_restore(mark);
                }
            }
        }
    }

    // The files are renamed, then the texts written; a failure puts back
    // what was done.
    String froms[3] = {};
    String tos[3] = {};
    u32 rename_count = 0;
    froms[rename_count] = old_path;
    tos[rename_count++] = new_path;
    if (project) {
        static const String companions[] = { STR(".filters"), STR(".user") };
        for (u32 i = 0; i < ARRAY_COUNT(companions); ++i) {
            String from = str_concat(arena, old_path, companions[i]);
            String to = str_concat(arena, new_path, companions[i]);
            if (!from.len || !to.len || !platform_file_exists(scratch, from)) continue;
            if (!path_eq(from, to) && scaffold_exists(scratch, to)) continue;
            froms[rename_count] = from;
            tos[rename_count++] = to;
        }
    }
    u32 renamed = 0;
    for (; renamed < rename_count; ++renamed) {
        if (!platform_replace_file(scratch, froms[renamed], tos[renamed])) break;
    }
    b32 ok = renamed == rename_count;
    if (!ok) scaffold_error(error, capacity, "Unable to rename ", froms[renamed], ".");
    u32 written = 0;
    if (ok) {
        for (; written < rewrite_count; ++written) {
            const ScaffoldRewrite* r = &rewrites[written];
            if (!scaffold_replace_text(arena, scratch, r->path, r->bom, r->after)) break;
        }
        ok = written == rewrite_count;
        if (!ok) scaffold_error(error, capacity, "Unable to write ", rewrites[written].path, ".");
    }
    if (!ok) {
        for (u32 i = written; i-- > 0;) {
            scaffold_replace_text(arena, scratch, rewrites[i].path, rewrites[i].bom, rewrites[i].before);
        }
        for (u32 i = renamed; i-- > 0;) platform_replace_file(scratch, tos[i], froms[i]);
        return 0;
    }
    return 1;
}

b32 scaffold_rename(Arena* arena, Arena* scratch, String solution_path, String project_path, String old_path,
                    String new_path, char* error, u32 error_capacity) {
    if (error && error_capacity) error[0] = 0;
    ArenaMark mark = arena_mark(arena);
    ArenaMark scratch_mark = arena_mark(scratch);
    b32 ok = scaffold_rename_files(arena, scratch, solution_path, project_path, old_path, new_path, error,
                                   error_capacity);
    arena_restore(scratch_mark);
    arena_restore(mark);
    return ok;
}

// ---------------------------------------------------------------------------
// Deleting.

// Whether every entry of an attribute's list names the file (*matched: how
// many do). Entries are separated by ';'; blank ones do not count.
static void scaffold_list_matches(Arena* arena, String raw, String dir, String target, u32* entries, u32* matched) {
    *entries = 0;
    *matched = 0;
    u32 start = 0;
    while (start <= raw.len) {
        u32 end = str_find_char(raw, ';', start);
        if (end == INVALID_INDEX) end = raw.len;
        String entry = str_trim(str_make(raw.data + start, end - start));
        if (entry.len) {
            ++*entries;
            ArenaMark mark = arena_mark(arena);
            String decoded = scaffold_msbuild_unescape(arena, xml_decode(arena, entry));
            if (scaffold_spec_names(arena, dir, decoded, target)) ++*matched;
            arena_restore(mark);
        }
        start = end + 1;
    }
}

// The entries of a list that do not name the file, joined by ';' (raw, as
// written), built in `arena`.
static String scaffold_list_without(Arena* arena, String raw, String dir, String target) {
    // The kept entries are found first (decoding uses the arena too).
    u32 starts[SCAFFOLD_MAX_EDITS];
    u32 ends[SCAFFOLD_MAX_EDITS];
    u32 kept = 0;
    u32 start = 0;
    while (start <= raw.len && kept < SCAFFOLD_MAX_EDITS) {
        u32 end = str_find_char(raw, ';', start);
        if (end == INVALID_INDEX) end = raw.len;
        String entry = str_trim(str_make(raw.data + start, end - start));
        if (entry.len) {
            ArenaMark mark = arena_mark(arena);
            String decoded = scaffold_msbuild_unescape(arena, xml_decode(arena, entry));
            b32 names = scaffold_spec_names(arena, dir, decoded, target);
            arena_restore(mark);
            if (!names) {
                starts[kept] = (u32)(entry.data - raw.data);
                ends[kept] = starts[kept] + entry.len;
                ++kept;
            }
        }
        start = end + 1;
    }
    ScaffoldText t;
    st_begin(&t, arena);
    for (u32 i = 0; i < kept; ++i) {
        if (i) st_cstr(&t, ";");
        st_put(&t, str_make(raw.data + starts[i], ends[i] - starts[i]));
    }
    return st_end(&t);
}

b32 scaffold_remove_item(Arena* arena, String text, String project_dir, String path, String* out, u32* count,
                         const char** error) {
    *out = str_make("", 0);
    *count = 0;
    *error = 0;
    if (!path.len) {
        *error = "the file has no name";
        return 0;
    }
    ScaffoldEdits edits;
    edits.count = 0;
    edits.full = 0;
    u32 removed = 0;
    ArenaMark mark = arena_mark(arena);
    String target = path_join_normalize(arena, path, STR(""), PATH_SEP);
    // Replacement lists stay in the arena until the text is built.
    XmlParser parser;
    xml_init(&parser, text);
    XmlToken token;
    memset(&token, 0, sizeof(token));
    b32 root = 0;
    b32 group = 0;
    u32 group_start = 0, group_inner = 0, group_children = 0, group_whole = 0, group_first = 0;
    while (xml_next(&parser, &token)) {
        u32 at = token.name.data ? scaffold_offset(text, token.name) : INVALID_INDEX;
        if (token.kind == XML_TOKEN_CLOSE && token.depth == 2 && group) {
            group = 0;
            if (!group_whole || group_whole != group_children || at == INVALID_INDEX || at < 2) continue;
            // Left without items (nothing but spaces in it), the group goes too.
            u32 close = at - 2;
            b32 blank = 1;
            u32 from = group_inner;
            for (u32 i = group_first; i < edits.count && blank; ++i) {
                blank = edits.edits[i].start >= from && scaffold_blank(text, from, edits.edits[i].start);
                from = edits.edits[i].end;
            }
            blank = blank && from <= close && scaffold_blank(text, from, close);
            if (!blank) continue;
            u32 start = group_start;
            u32 end = (u32)(parser.at - text.data);
            scaffold_widen_to_lines(text, &start, &end);
            edits.count = group_first;
            scaffold_edit(&edits, start, end, str_make("", 0), SCAFFOLD_ESCAPE_NONE);
            continue;
        }
        if (token.kind != XML_TOKEN_OPEN) continue;
        String element = xml_local_name(token.name);
        if (token.depth == 1) {
            root = element == STR("Project");
            if (!root) break;
            continue;
        }
        if (token.depth == 2) {
            group = element == STR("ItemGroup") && !token.self_closing && at != INVALID_INDEX && at >= 1;
            if (!group) {
                xml_skip_element(&parser, &token);
                continue;
            }
            group_start = at - 1;
            group_inner = (u32)(parser.at - text.data);
            group_children = 0;
            group_whole = 0;
            group_first = edits.count;
            continue;
        }
        if (!group || at == INVALID_INDEX || at < 1) {
            xml_skip_element(&parser, &token);
            continue;
        }
        ++group_children;
        u32 start = at - 1;
        // Whole: one of its attributes names the file and nothing else.
        b32 whole = 0;
        u32 partial_count = 0;
        String partial_raw[3];
        String attrs = token.attrs;
        String name = str_make("", 0);
        String raw = str_make("", 0);
        while (xml_next_attr(&attrs, &name, &raw)) {
            if (name != STR("Include") && name != STR("Update") && name != STR("Remove")) continue;
            if (scaffold_offset(text, raw) == INVALID_INDEX) continue;
            u32 entries = 0, matched = 0;
            scaffold_list_matches(arena, raw, project_dir, target, &entries, &matched);
            if (!matched) continue;
            if (matched == entries) whole = 1;
            else if (partial_count < 3) partial_raw[partial_count++] = raw;
            removed += matched;
        }
        xml_skip_element(&parser, &token);
        if (whole) {
            u32 end = (u32)(parser.at - text.data);
            scaffold_widen_to_lines(text, &start, &end);
            scaffold_edit(&edits, start, end, str_make("", 0), SCAFFOLD_ESCAPE_NONE);
            ++group_whole;
            continue;
        }
        for (u32 i = 0; i < partial_count; ++i) {
            u32 raw_at = scaffold_offset(text, partial_raw[i]);
            String rest = scaffold_list_without(arena, partial_raw[i], project_dir, target);
            if (!rest.len) {
                edits.full = 1;
                break;
            }
            scaffold_edit(&edits, raw_at, raw_at + partial_raw[i].len, rest, SCAFFOLD_ESCAPE_NONE);
        }
    }
    if (!root || parser.error) {
        arena_restore(mark);
        *error = "it is not an MSBuild project file this can edit";
        return 0;
    }
    if (edits.full) {
        arena_restore(mark);
        *error = "it lists the file too many times";
        return 0;
    }
    if (!edits.count) {
        arena_restore(mark);
        *out = text;
        return 1;
    }
    // The replacement lists sit in the arena below the new text.
    *out = scaffold_apply_edits(arena, text, &edits);
    if (!out->len && text.len) {
        arena_restore(mark);
        *error = "there is not enough memory";
        return 0;
    }
    *count = removed;
    return 1;
}

// Whether `s` contains `needle`, ignoring ASCII case.
static b32 scaffold_contains_nocase(String s, String needle) {
    if (!needle.len || needle.len > s.len) return 0;
    for (u32 i = 0; i + needle.len <= s.len; ++i) {
        if (str_eq_nocase(str_make(s.data + i, needle.len), needle)) return 1;
    }
    return 0;
}

// The GUID of a .sln Project line: the quoted string after its path.
static String sln_project_guid(String line, u32 path_end) {
    u32 open = str_find_char(line, '"', path_end + 1);
    if (open == INVALID_INDEX) return str_make("", 0);
    u32 close = str_find_char(line, '"', open + 1);
    if (close == INVALID_INDEX) return str_make("", 0);
    String guid = str_trim(str_make(line.data + open + 1, close - open - 1));
    return guid.len >= 32 ? guid : str_make("", 0);
}

b32 scaffold_remove_from_solution(Arena* arena, String text, b32 slnx, String solution_dir, String path, String* out,
                                  u32* count, const char** error) {
    *out = str_make("", 0);
    *count = 0;
    *error = 0;
    if (!path.len) {
        *error = "the file has no name";
        return 0;
    }
    ScaffoldEdits edits;
    edits.count = 0;
    edits.full = 0;
    u32 removed = 0;
    ArenaMark mark = arena_mark(arena);
    String target = path_join_normalize(arena, path, STR(""), PATH_SEP);
    b32 valid = 0;
    if (slnx) {
        XmlParser parser;
        xml_init(&parser, text);
        XmlToken token;
        memset(&token, 0, sizeof(token));
        while (xml_next(&parser, &token)) {
            if (token.kind != XML_TOKEN_OPEN) continue;
            String name = xml_local_name(token.name);
            if (token.depth == 1) {
                valid = name == STR("Solution");
                if (!valid) break;
                continue;
            }
            const char* attribute = name == STR("Project") || name == STR("File") ? "Path"
                                    : name == STR("BuildDependency")              ? "Project"
                                                                                  : 0;
            String raw = str_make("", 0);
            u32 at = scaffold_offset(text, token.name);
            if (!attribute || at == INVALID_INDEX || at < 1 || !xml_attr(token.attrs, str_cstr(attribute), &raw)) {
                continue;
            }
            ArenaMark inner = arena_mark(arena);
            String decoded = str_trim(xml_decode(arena, raw));
            b32 names = decoded.len && scaffold_spec_names(arena, solution_dir, decoded, target);
            arena_restore(inner);
            if (!names) continue;
            u32 start = at - 1;
            xml_skip_element(&parser, &token);
            u32 end = (u32)(parser.at - text.data);
            scaffold_widen_to_lines(text, &start, &end);
            scaffold_edit(&edits, start, end, str_make("", 0), SCAFFOLD_ESCAPE_NONE);
            ++removed;
        }
        valid = valid && !parser.error;
    } else {
        // The project's GUID first: other projects' sections may name it
        // before its own lines.
        String guid = str_make("", 0);
        u32 at = 0;
        SlnLine line;
        memset(&line, 0, sizeof(line));
        while (sln_next_line(text, &at, &line)) {
            String t = line.trimmed;
            if (str_starts_with(t, STR("Microsoft Visual Studio Solution File"))) valid = 1;
            u32 name_start = 0, name_end = 0, path_start = 0, path_end = 0;
            if (guid.len || !str_starts_with(t, STR("Project(\"")) ||
                !sln_project_fields(t, &name_start, &name_end, &path_start, &path_end)) {
                continue;
            }
            ArenaMark inner = arena_mark(arena);
            b32 names = scaffold_spec_names(arena, solution_dir, str_make(t.data + path_start, path_end - path_start),
                                            target);
            arena_restore(inner);
            if (names) {
                guid = sln_project_guid(t, path_end);
                if (!guid.len) guid = STR("?");   // its lines go, nothing else matches
            }
        }
        at = 0;
        b32 items = 0;
        b32 in_project = 0;
        while (valid && sln_next_line(text, &at, &line)) {
            String t = line.trimmed;
            if (in_project) {
                // Everything up to and with its EndProject.
                scaffold_edit(&edits, line.start, line.next, str_make("", 0), SCAFFOLD_ESCAPE_NONE);
                if (t == STR("EndProject")) in_project = 0;
                continue;
            }
            if (str_starts_with(t, STR("ProjectSection(SolutionItems)"))) {
                items = 1;
                continue;
            }
            if (str_starts_with(t, STR("EndProjectSection"))) {
                items = 0;
                continue;
            }
            u32 name_start = 0, name_end = 0, path_start = 0, path_end = 0;
            if (str_starts_with(t, STR("Project(\"")) &&
                sln_project_fields(t, &name_start, &name_end, &path_start, &path_end)) {
                ArenaMark inner = arena_mark(arena);
                b32 names = scaffold_spec_names(arena, solution_dir,
                                                str_make(t.data + path_start, path_end - path_start), target);
                arena_restore(inner);
                if (names) {
                    scaffold_edit(&edits, line.start, line.next, str_make("", 0), SCAFFOLD_ESCAPE_NONE);
                    in_project = 1;
                    ++removed;
                }
                continue;
            }
            if (guid.len > 1 && scaffold_contains_nocase(t, guid)) {
                scaffold_edit(&edits, line.start, line.next, str_make("", 0), SCAFFOLD_ESCAPE_NONE);
                continue;
            }
            if (!items) continue;
            u32 equals = str_find(t, STR(" = "), 0);
            if (equals == INVALID_INDEX) continue;
            String left = str_trim(str_prefix(t, equals));
            ArenaMark inner = arena_mark(arena);
            b32 names = left.len && scaffold_spec_names(arena, solution_dir, left, target);
            arena_restore(inner);
            if (names) {
                scaffold_edit(&edits, line.start, line.next, str_make("", 0), SCAFFOLD_ESCAPE_NONE);
                ++removed;
            }
        }
    }
    arena_restore(mark);
    if (!valid) {
        *error = "it is not a solution file this can edit";
        return 0;
    }
    if (edits.full) {
        *error = "it lists the file too many times";
        return 0;
    }
    if (!edits.count) {
        *out = text;
        return 1;
    }
    *out = scaffold_apply_edits(arena, text, &edits);
    if (!out->len && text.len) {
        *error = "there is not enough memory";
        return 0;
    }
    *count = removed;
    return 1;
}

// How long the Recycle Bin helper may take.
#define SCAFFOLD_RECYCLE_TIMEOUT_MS 60000

// Moves the file to the Recycle Bin with the `recycle` helper, or deletes it
// for good when there is none. Returns 1 once the file is gone.
static b32 scaffold_recycle(Arena* arena, Arena* scratch, String recycle, String path) {
    if (!recycle.len) return platform_delete_file(scratch, path);
    u32 capacity = recycle.len + 2 * path.len + 64;
    char* line = (char*)arena_push(arena, capacity, 1);
    if (!line) return 0;
    u32 length = recycle.len;
    memcpy(line, recycle.data, length);
    line[length] = 0;
    if (!platform_append_argument(line, &length, capacity, STR("--recycle")) ||
        !platform_append_argument(line, &length, capacity, path)) {
        return 0;
    }
    PlatformProcess process;
    memset(&process, 0, sizeof(process));
    if (!platform_process_start(&process, scratch, str_make(line, length), str_make("", 0), PLATFORM_PROCESS_GUI)) {
        return 0;
    }
    s32 code = 1;
    b32 exited = platform_process_wait(&process, SCAFFOLD_RECYCLE_TIMEOUT_MS, &code);
    if (!exited) platform_process_kill(&process);
    platform_process_close(&process);
    return exited && code == 0 && !platform_file_exists(scratch, path);
}

static b32 scaffold_delete_files(Arena* arena, Arena* scratch, String solution_path, String project_path, String path,
                                 u32 mode, String recycle, char* error, u32 capacity) {
    char reason[512];
    const char* why = 0;
    if (!path.len) {
        scaffold_error(error, capacity, "", path, "Nothing to delete.");
        return 0;
    }
    b32 project = project_path.len && path_eq(project_path, path);
    b32 item = project_path.len && !project;
    b32 folder = solution_path.len && char_is_sep(solution_path.data[solution_path.len - 1]);
    b32 edit_solution = !item && !folder && solution_path.len;
    b32 delete_file = mode == SCAFFOLD_DELETE_FILE && !project;
    b32 exists = platform_file_exists(scratch, path);
    if (delete_file && !exists && platform_directory_exists(scratch, path)) {
        scaffold_error(error, capacity, "", path, " is a folder.");
        return 0;
    }

    ScaffoldRewrite rewrites[3];
    memset(rewrites, 0, sizeof(rewrites));
    u32 rewrite_count = 0;
    u32 listed = 0;
    if (item) {
        String filters = str_concat(arena, project_path, STR(".filters"));
        String paths[2] = { project_path, filters };
        for (u32 i = 0; i < 2; ++i) {
            if (i == 1 && (!filters.len || !platform_file_exists(scratch, filters))) continue;
            ScaffoldRewrite* r = &rewrites[rewrite_count];
            r->path = paths[i];
            if (!scaffold_read_text(arena, scratch, r->path, "Unable to read ", &r->before, &r->bom, error,
                                    capacity)) {
                return 0;
            }
            u32 count = 0;
            if (!scaffold_remove_item(arena, r->before, path_directory(project_path), path, &r->after, &count, &why)) {
                snprintf(reason, sizeof(reason), ": %s.", why ? why : "there is not enough memory");
                scaffold_error(error, capacity, "Unable to remove the file from ", r->path, reason);
                return 0;
            }
            if (count) {
                ++rewrite_count;
                if (i == 0) listed += count;
            }
        }
    }
    if (edit_solution) {
        ScaffoldRewrite* r = &rewrites[rewrite_count];
        r->path = solution_path;
        if (!scaffold_read_text(arena, scratch, solution_path, "Unable to read the solution ", &r->before, &r->bom,
                                error, capacity)) {
            return 0;
        }
        b32 slnx = str_eq_nocase(path_extension(solution_path), STR(".slnx"));
        u32 count = 0;
        if (!scaffold_remove_from_solution(arena, r->before, slnx, path_directory(solution_path), path, &r->after,
                                           &count, &why)) {
            snprintf(reason, sizeof(reason), ": %s.", why ? why : "there is not enough memory");
            scaffold_error(error, capacity, "Unable to remove it from ", solution_path, reason);
            return 0;
        }
        if (count) {
            ++rewrite_count;
            listed += count;
        }
    }
    if (project && !listed) {
        scaffold_error(error, capacity, "Unable to remove ", path, ": the solution does not list it.");
        return 0;
    }
    if (!delete_file && !listed) {
        scaffold_error(error, capacity, "Unable to remove ", path,
                       ": no project or solution file lists it (it may be included by a wildcard).");
        return 0;
    }
    if (delete_file && !exists && !listed) {
        scaffold_error(error, capacity, "", path, " does not exist.");
        return 0;
    }

    u32 written = 0;
    for (; written < rewrite_count; ++written) {
        const ScaffoldRewrite* r = &rewrites[written];
        if (!scaffold_replace_text(arena, scratch, r->path, r->bom, r->after)) break;
    }
    b32 ok = written == rewrite_count;
    if (!ok) scaffold_error(error, capacity, "Unable to write ", rewrites[written].path, ".");
    if (ok && delete_file && exists && !scaffold_recycle(arena, scratch, recycle, path)) {
        ok = 0;
        scaffold_error(error, capacity, "Unable to delete ", path,
                       recycle.len ? " (it could not be moved to the Recycle Bin)." : ".");
    }
    if (!ok) {
        for (u32 i = written; i-- > 0;) {
            scaffold_replace_text(arena, scratch, rewrites[i].path, rewrites[i].bom, rewrites[i].before);
        }
        return 0;
    }
    return 1;
}

b32 scaffold_delete(Arena* arena, Arena* scratch, String solution_path, String project_path, String path, u32 mode,
                    String recycle, char* error, u32 error_capacity) {
    if (error && error_capacity) error[0] = 0;
    ArenaMark mark = arena_mark(arena);
    ArenaMark scratch_mark = arena_mark(scratch);
    b32 ok = scaffold_delete_files(arena, scratch, solution_path, project_path, path, mode, recycle, error,
                                   error_capacity);
    arena_restore(scratch_mark);
    arena_restore(mark);
    return ok;
}

// ---------------------------------------------------------------------------
// The linker subsystem (Console or Windows).

b32 scaffold_set_subsystem(Arena* arena, String text, b32 windows, String* out, u32* count, const char** error) {
    *out = str_make("", 0);
    *count = 0;
    *error = 0;
    String subsystem = windows ? STR("Windows") : STR("Console");
    String macro = windows ? STR("_WINDOWS") : STR("_CONSOLE");
    String other_macro = windows ? STR("_CONSOLE") : STR("_WINDOWS");
    ScaffoldEdits edits;
    edits.count = 0;
    edits.full = 0;
    XmlParser parser;
    xml_init(&parser, text);
    XmlToken token;
    memset(&token, 0, sizeof(token));
    b32 root = 0;
    // Where the parser is: in an <ItemDefinitionGroup> (depth 2), its <Link>
    // or <ClCompile> (3), and their <SubSystem> or <PreprocessorDefinitions>
    // (4); or in a <PropertyGroup>'s <ConfigurationType>.
    b32 definitions = 0, link = 0, compile = 0, in_subsystem = 0, in_defines = 0;
    b32 properties = 0, in_type = 0;
    b32 any_subsystem = 0, any_type = 0, application = 0;
    while (xml_next(&parser, &token)) {
        if (token.kind == XML_TOKEN_CLOSE) {
            if (token.depth == 2) definitions = properties = 0;
            if (token.depth == 3) link = compile = in_type = 0;
            if (token.depth == 4) in_subsystem = in_defines = 0;
            continue;
        }
        if (token.kind == XML_TOKEN_OPEN) {
            String name = xml_local_name(token.name);
            if (token.depth == 1) {
                root = name == STR("Project");
                if (!root) break;
                continue;
            }
            if (token.self_closing) continue;
            if (token.depth == 2) {
                definitions = name == STR("ItemDefinitionGroup");
                properties = name == STR("PropertyGroup");
            }
            if (token.depth == 3) {
                link = definitions && name == STR("Link");
                compile = definitions && name == STR("ClCompile");
                in_type = properties && name == STR("ConfigurationType");
            }
            if (token.depth == 4) {
                in_subsystem = link && name == STR("SubSystem");
                in_defines = compile && name == STR("PreprocessorDefinitions");
            }
            continue;
        }
        if (token.kind != XML_TOKEN_TEXT) continue;
        u32 base = scaffold_offset(text, token.text);
        if (base == INVALID_INDEX) continue;
        // The text without the spaces around it.
        u32 a = 0;
        while (a < token.text.len && char_is_space(token.text.data[a])) ++a;
        u32 b = token.text.len;
        while (b > a && char_is_space(token.text.data[b - 1])) --b;
        String value = str_make(token.text.data + a, b - a);
        if (in_type && value.len) {
            any_type = 1;
            if (str_eq_nocase(value, STR("Application"))) application = 1;
        } else if (in_subsystem && value.len) {
            any_subsystem = 1;
            if (value != subsystem) scaffold_edit(&edits, base + a, base + b, subsystem, SCAFFOLD_ESCAPE_NONE);
        } else if (in_defines) {
            // Each entry of the list on its own.
            u32 start = 0;
            while (start <= value.len) {
                u32 end = str_find_char(value, ';', start);
                if (end == INVALID_INDEX) end = value.len;
                u32 x = start, y = end;
                while (x < y && char_is_space(value.data[x])) ++x;
                while (y > x && char_is_space(value.data[y - 1])) --y;
                if (str_make(value.data + x, y - x) == other_macro) {
                    scaffold_edit(&edits, base + a + x, base + a + y, macro, SCAFFOLD_ESCAPE_NONE);
                }
                start = end + 1;
            }
        }
    }
    if (!root || parser.error) {
        *error = "it is not an MSBuild project file this can edit";
        return 0;
    }
    if (any_type && !application) {
        *error = "it does not build a program (only an application's linker has a subsystem)";
        return 0;
    }
    if (edits.full) {
        *error = "it sets the subsystem in too many places";
        return 0;
    }
    if (!any_subsystem) {
        // Nothing sets it: one unconditional item definition does, for every
        // configuration (after theirs, where scaffold_add_item puts items).
        // The macros change first.
        String changed = edits.count ? scaffold_apply_edits(arena, text, &edits) : text;
        if (!changed.len) {
            *error = "there is not enough memory";
            return 0;
        }
        u32 at = 0;
        b32 own_line = 0;
        if (!scaffold_insert_point(changed, &at, &own_line, error)) return 0;
        String nl = scaffold_newline(changed);
        ScaffoldText t;
        st_begin(&t, arena);
        st_put(&t, str_prefix(changed, at));
        if (!own_line) st_put(&t, nl);
        st_cstr(&t, "  <ItemDefinitionGroup>");
        st_put(&t, nl);
        st_cstr(&t, "    <Link>");
        st_put(&t, nl);
        st_cstr(&t, "      <SubSystem>");
        st_put(&t, subsystem);
        st_cstr(&t, "</SubSystem>");
        st_put(&t, nl);
        st_cstr(&t, "    </Link>");
        st_put(&t, nl);
        st_cstr(&t, "  </ItemDefinitionGroup>");
        st_put(&t, nl);
        if (!own_line) st_cstr(&t, "  ");
        st_put(&t, str_skip(changed, at));
        *out = st_end(&t);
        if (!out->len) {
            *error = "there is not enough memory";
            return 0;
        }
        *count = edits.count + 1;
        return 1;
    }
    if (!edits.count) {
        *out = text;
        return 1;
    }
    *out = scaffold_apply_edits(arena, text, &edits);
    if (!out->len) {
        *error = "there is not enough memory";
        return 0;
    }
    *count = edits.count;
    return 1;
}

b32 scaffold_set_project_subsystem(Arena* arena, Arena* scratch, String project_path, b32 windows, char* error,
                                   u32 error_capacity) {
    if (error && error_capacity) error[0] = 0;
    if (!str_eq_nocase(path_extension(project_path), STR(".vcxproj"))) {
        scaffold_error(error, error_capacity, "Only C++ projects have a linker subsystem: ", project_path, ".");
        return 0;
    }
    ArenaMark mark = arena_mark(arena);
    ArenaMark scratch_mark = arena_mark(scratch);
    String project = str_make("", 0);
    b32 bom = 0;
    b32 ok = scaffold_read_text(arena, scratch, project_path, "Unable to read the project ", &project, &bom, error,
                                error_capacity);
    String edited = str_make("", 0);
    u32 changed = 0;
    const char* why = 0;
    if (ok && !scaffold_set_subsystem(arena, project, windows, &edited, &changed, &why)) {
        char reason[256];
        snprintf(reason, sizeof(reason), ": %s.", why ? why : "there is not enough memory");
        scaffold_error(error, error_capacity, "Unable to change the subsystem of ", path_file_name(project_path),
                       reason);
        ok = 0;
    }
    if (ok && changed && !scaffold_replace_text(arena, scratch, project_path, bom, edited)) {
        scaffold_error(error, error_capacity, "Unable to write the project ", project_path, ".");
        ok = 0;
    }
    arena_restore(scratch_mark);
    arena_restore(mark);
    return ok;
}
