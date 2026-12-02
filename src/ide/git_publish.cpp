// git_publish.cpp - Create Git Repository's requests, checks, templates and
// parsers (see git_publish.h).
#include "ide/git_publish.h"
#include "base/json.h"

#include <stdio.h>
#include <string.h>

// ---------------------------------------------------------------------------
// The fields.

static b32 git_publish_name_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
           c == '.';
}

static b32 git_publish_name_usable(String name) {
    if (!name.len || name.len > 100 || name == STR(".") || name == STR("..")) return 0;
    for (u32 i = 0; i < name.len; ++i) {
        if (!git_publish_name_char(name.data[i])) return 0;
    }
    return 1;
}

// A GitHub login: letters, digits and '-' (not first), 39 at most.
static b32 git_publish_login_usable(String login) {
    if (!login.len || login.len > 39 || login.data[0] == '-') return 0;
    for (u32 i = 0; i < login.len; ++i) {
        char c = login.data[i];
        b32 ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-';
        if (!ok) return 0;
    }
    return 1;
}

const char* git_publish_fields_check(String account, String name, String description) {
    if (account.len && !git_publish_login_usable(account)) return "That is not a GitHub account.";
    if (!name.len) return "Enter a name for the repository.";
    if (name.len > 100) return "The repository's name is longer than GitHub allows (100 characters).";
    if (!git_publish_name_usable(name)) {
        return "GitHub repository names have only letters, digits, '-', '_' and '.' (and are not \".\" or \"..\").";
    }
    if (description.len >= GIT_PUBLISH_DESCRIPTION_CAPACITY - 1) {
        return "The description is longer than GitHub allows (350 characters).";
    }
    for (u32 i = 0; i < description.len; ++i) {
        u8 c = (u8)description.data[i];
        if (c < 0x20 || c == 0x7F) return "The description must be one line of text.";
    }
    return 0;
}

u32 git_publish_default_name(String solution_name, char* out, u32 capacity) {
    if (!capacity) return 0;
    u32 n = 0;
    b32 dash = 0;
    for (u32 i = 0; i < solution_name.len && n < 100 && n + 1 < capacity; ++i) {
        char c = solution_name.data[i];
        if (git_publish_name_char(c)) {
            out[n++] = c;
            dash = 0;
        } else if (!dash && n) {
            out[n++] = '-';
            dash = 1;
        }
    }
    while (n && out[n - 1] == '-') --n;
    out[n] = 0;
    if (!git_publish_name_usable(str_make(out, n))) {
        out[0] = 0;
        return 0;
    }
    return n;
}

static void git_publish_set(char* dest, u32* dest_len, u32 capacity, String text) {
    u32 n = MIN(text.len, capacity - 1);
    if (n) memcpy(dest, text.data, n);
    dest[n] = 0;
    *dest_len = n;
}

u32 git_publish_format(const GitPublish* p, char* out, u32 capacity) {
    String account = str_make(p->account, MIN(p->account_len, (u32)sizeof(p->account)));
    String name = str_make(p->name, MIN(p->name_len, (u32)sizeof(p->name)));
    String description = str_make(p->description, MIN(p->description_len, (u32)sizeof(p->description)));
    if (!capacity || git_publish_fields_check(account, name, description)) return 0;
    int n = snprintf(out, capacity, "%s\n%.*s\n%.*s\n%.*s", p->is_private ? "private" : "public", (int)account.len,
                     account.data, (int)name.len, name.data, (int)description.len, description.data);
    if (n <= 0 || (u32)n >= capacity) {
        out[0] = 0;
        return 0;
    }
    return (u32)n;
}

b32 git_publish_parse(String arg, GitPublish* out) {
    memset(out, 0, sizeof(*out));
    String rest = arg, visibility, account, name;
    if (!str_next_token(&rest, '\n', &visibility) || !str_next_token(&rest, '\n', &account) ||
        !str_next_token(&rest, '\n', &name)) {
        return 0;
    }
    // str_next_token ends at the text's end too: the three lines must each
    // have had their line break.
    u32 breaks = 0;
    for (u32 i = 0; i < arg.len; ++i) breaks += arg.data[i] == '\n' ? 1u : 0u;
    if (breaks != 3) return 0;
    String description = rest;
    b32 is_private = visibility == STR("private");
    if (!is_private && visibility != STR("public")) return 0;
    if (account.len >= sizeof(out->account) || name.len >= sizeof(out->name) ||
        description.len >= sizeof(out->description) || git_publish_fields_check(account, name, description)) {
        return 0;
    }
    out->is_private = is_private;
    git_publish_set(out->account, &out->account_len, sizeof(out->account), account);
    git_publish_set(out->name, &out->name_len, sizeof(out->name), name);
    git_publish_set(out->description, &out->description_len, sizeof(out->description), description);
    return 1;
}

// ---------------------------------------------------------------------------
// The templates.

// GitHub's VisualStudio.gitignore (https://github.com/github/gitignore,
// CC0), which Visual Studio writes for a new repository, with this IDE's
// caches added after .vs/.
static const char git_publish_gitignore_text[] =
    "## Ignore Visual Studio temporary files, build results, and\n"
    "## files generated by popular Visual Studio add-ons.\n"
    "##\n"
    "## Get latest from https://github.com/github/gitignore/blob/main/VisualStudio.gitignore\n"
    "\n"
    "# User-specific files\n"
    "*.rsuser\n"
    "*.suo\n"
    "*.user\n"
    "*.userosscache\n"
    "*.sln.docstates\n"
    "*.env\n"
    "\n"
    "# User-specific files (MonoDevelop/Xamarin Studio)\n"
    "*.userprefs\n"
    "\n"
    "# Mono auto generated files\n"
    "mono_crash.*\n"
    "\n"
    "# Build results\n"
    "[Dd]ebug/\n"
    "[Dd]ebugPublic/\n"
    "[Rr]elease/\n"
    "[Rr]eleases/\n"
    "\n"
    "[Dd]ebug/x64/\n"
    "[Dd]ebugPublic/x64/\n"
    "[Rr]elease/x64/\n"
    "[Rr]eleases/x64/\n"
    "bin/x64/\n"
    "obj/x64/\n"
    "\n"
    "[Dd]ebug/x86/\n"
    "[Dd]ebugPublic/x86/\n"
    "[Rr]elease/x86/\n"
    "[Rr]eleases/x86/\n"
    "bin/x86/\n"
    "obj/x86/\n"
    "\n"
    "[Ww][Ii][Nn]32/\n"
    "[Aa][Rr][Mm]/\n"
    "[Aa][Rr][Mm]64/\n"
    "[Aa][Rr][Mm]64[Ee][Cc]/\n"
    "bld/\n"
    "[Oo]bj/\n"
    "[Oo]ut/\n"
    "[Ll]og/\n"
    "[Ll]ogs/\n"
    "\n"
    "# Build results on 'Bin' directories\n"
    "**/[Bb]in/*\n"
    "# Uncomment if you have tasks that rely on *.refresh files to move binaries\n"
    "# (https://github.com/github/gitignore/pull/3736)\n"
    "#!**/[Bb]in/*.refresh\n"
    "\n"
    "# Cache/options directory generated by Visual Studio since 2015\n"
    ".vs/\n"
    "\n"
    "# Jooballin IDE's caches (the symbol index and the session) and its temporary save files\n"
    ".jooballin/\n"
    "*.jooballin-save\n"
    "# Uncomment if you have tasks that create the project's static files in wwwroot\n"
    "#wwwroot/\n"
    "\n"
    "# Visual Studio 2017 auto generated files\n"
    "Generated\\ Files/\n"
    "\n"
    "# MSTest test Results\n"
    "[Tt]est[Rr]esult*/\n"
    "[Bb]uild[Ll]og.*\n"
    "*.trx\n"
    "\n"
    "# NUnit\n"
    "*.VisualState.xml\n"
    "TestResult.xml\n"
    "nunit-*.xml\n"
    "\n"
    "# Approval Tests result files\n"
    "*.received.*\n"
    "\n"
    "# Build Results of an ATL Project\n"
    "[Dd]ebugPS/\n"
    "[Rr]eleasePS/\n"
    "dlldata.c\n"
    "\n"
    "# Benchmark Results\n"
    "BenchmarkDotNet.Artifacts/\n"
    "\n"
    "# .NET Core\n"
    "project.lock.json\n"
    "project.fragment.lock.json\n"
    "artifacts/\n"
    ".artifacts/\n"
    "\n"
    "# ASP.NET Scaffolding\n"
    "ScaffoldingReadMe.txt\n"
    "\n"
    "# StyleCop\n"
    "StyleCopReport.xml\n"
    "\n"
    "# Files built by Visual Studio\n"
    "*_i.c\n"
    "*_p.c\n"
    "*_h.h\n"
    "*_i.h\n"
    "*.ilk\n"
    "*.meta\n"
    "*.obj\n"
    "*.idb\n"
    "*.iobj\n"
    "*.pch\n"
    "*.pdb\n"
    "*.ipdb\n"
    "*.pgc\n"
    "*.pgd\n"
    "*.rsp\n"
    "# but not Directory.Build.rsp, as it configures directory-level build defaults\n"
    "!Directory.Build.rsp\n"
    "*.sbr\n"
    "*.tlb\n"
    "*.tli\n"
    "*.tlh\n"
    "*.tmp\n"
    "*.tmp_proj\n"
    "*_wpftmp.csproj\n"
    "*.log\n"
    "*.tlog\n"
    "*.vspscc\n"
    "*.vssscc\n"
    ".builds\n"
    "*.pidb\n"
    "*.svclog\n"
    "*.scc\n"
    "\n"
    "# Chutzpah Test files\n"
    "_Chutzpah*\n"
    "\n"
    "# Visual C++ cache files\n"
    "ipch/\n"
    "*.aps\n"
    "*.ncb\n"
    "*.opendb\n"
    "*.opensdf\n"
    "*.sdf\n"
    "*.cachefile\n"
    "*.VC.db\n"
    "*.VC.VC.opendb\n"
    "\n"
    "# Visual Studio profiler\n"
    "*.psess\n"
    "*.vsp\n"
    "*.vspx\n"
    "*.sap\n"
    "\n"
    "# Visual Studio Trace Files\n"
    "*.e2e\n"
    "\n"
    "# TFS 2012 Local Workspace\n"
    "$tf/\n"
    "\n"
    "# Guidance Automation Toolkit\n"
    "*.gpState\n"
    "\n"
    "# ReSharper is a .NET coding add-in\n"
    "_ReSharper*/\n"
    "*.[Rr]e[Ss]harper\n"
    "*.DotSettings.user\n"
    "\n"
    "# TeamCity is a build add-in\n"
    "_TeamCity*\n"
    "\n"
    "# DotCover is a Code Coverage Tool\n"
    "*.dotCover\n"
    "\n"
    "# AxoCover is a Code Coverage Tool\n"
    ".axoCover/*\n"
    "!.axoCover/settings.json\n"
    "\n"
    "# Coverlet is a free, cross platform Code Coverage Tool\n"
    "coverage*.json\n"
    "coverage*.xml\n"
    "coverage*.info\n"
    "\n"
    "# Visual Studio code coverage results\n"
    "*.coverage\n"
    "*.coveragexml\n"
    "\n"
    "# NCrunch\n"
    "_NCrunch_*\n"
    ".NCrunch_*\n"
    ".*crunch*.local.xml\n"
    "nCrunchTemp_*\n"
    "\n"
    "# MightyMoose\n"
    "*.mm.*\n"
    "AutoTest.Net/\n"
    "\n"
    "# Web workbench (sass)\n"
    ".sass-cache/\n"
    "\n"
    "# Installshield output folder\n"
    "[Ee]xpress/\n"
    "\n"
    "# DocProject is a documentation generator add-in\n"
    "DocProject/buildhelp/\n"
    "DocProject/Help/*.HxT\n"
    "DocProject/Help/*.HxC\n"
    "DocProject/Help/*.hhc\n"
    "DocProject/Help/*.hhk\n"
    "DocProject/Help/*.hhp\n"
    "DocProject/Help/Html2\n"
    "DocProject/Help/html\n"
    "\n"
    "# Click-Once directory\n"
    "publish/\n"
    "\n"
    "# Publish Web Output\n"
    "*.[Pp]ublish.xml\n"
    "*.azurePubxml\n"
    "# Note: Comment the next line if you want to checkin your web deploy settings,\n"
    "# but database connection strings (with potential passwords) will be unencrypted\n"
    "*.pubxml\n"
    "*.publishproj\n"
    "\n"
    "# Microsoft Azure Web App publish settings. Comment the next line if you want to\n"
    "# checkin your Azure Web App publish settings, but sensitive information contained\n"
    "# in these scripts will be unencrypted\n"
    "PublishScripts/\n"
    "\n"
    "# NuGet Packages\n"
    "*.nupkg\n"
    "# NuGet Symbol Packages\n"
    "*.snupkg\n"
    "# The packages folder can be ignored because of Package Restore\n"
    "**/[Pp]ackages/*\n"
    "# except build/, which is used as an MSBuild target.\n"
    "!**/[Pp]ackages/build/\n"
    "# Uncomment if necessary however generally it will be regenerated when needed\n"
    "#!**/[Pp]ackages/repositories.config\n"
    "# NuGet v3's project.json files produces more ignorable files\n"
    "*.nuget.props\n"
    "*.nuget.targets\n"
    "\n"
    "# Microsoft Azure Build Output\n"
    "csx/\n"
    "*.build.csdef\n"
    "\n"
    "# Microsoft Azure Emulator\n"
    "ecf/\n"
    "rcf/\n"
    "\n"
    "# Windows Store app package directories and files\n"
    "AppPackages/\n"
    "BundleArtifacts/\n"
    "Package.StoreAssociation.xml\n"
    "_pkginfo.txt\n"
    "*.appx\n"
    "*.appxbundle\n"
    "*.appxupload\n"
    "\n"
    "# Visual Studio cache files\n"
    "# files ending in .cache can be ignored\n"
    "*.[Cc]ache\n"
    "# but keep track of directories ending in .cache\n"
    "!?*.[Cc]ache/\n"
    "\n"
    "# Others\n"
    "ClientBin/\n"
    "~$*\n"
    "*~\n"
    "*.dbmdl\n"
    "*.dbproj.schemaview\n"
    "*.jfm\n"
    "*.pfx\n"
    "*.publishsettings\n"
    "orleans.codegen.cs\n"
    "\n"
    "# Since there are multiple workflows, uncomment next line to ignore bower_components\n"
    "# (https://github.com/github/gitignore/pull/1529#issuecomment-104372622)\n"
    "#bower_components/\n"
    "\n"
    "# RIA/Silverlight projects\n"
    "Generated_Code/\n"
    "\n"
    "# Backup & report files from converting an old project file\n"
    "# to a newer Visual Studio version. Backup files are not needed,\n"
    "# because we have git ;-)\n"
    "_UpgradeReport_Files/\n"
    "Backup*/\n"
    "UpgradeLog*.XML\n"
    "UpgradeLog*.htm\n"
    "ServiceFabricBackup/\n"
    "*.rptproj.bak\n"
    "\n"
    "# SQL Server files\n"
    "*.mdf\n"
    "*.ldf\n"
    "*.ndf\n"
    "\n"
    "# Business Intelligence projects\n"
    "*.rdl.data\n"
    "*.bim.layout\n"
    "*.bim_*.settings\n"
    "*.rptproj.rsuser\n"
    "*- [Bb]ackup.rdl\n"
    "*- [Bb]ackup ([0-9]).rdl\n"
    "*- [Bb]ackup ([0-9][0-9]).rdl\n"
    "\n"
    "# Microsoft Fakes\n"
    "FakesAssemblies/\n"
    "\n"
    "# GhostDoc plugin setting file\n"
    "*.GhostDoc.xml\n"
    "\n"
    "# Node.js Tools for Visual Studio\n"
    ".ntvs_analysis.dat\n"
    "node_modules/\n"
    "\n"
    "# Visual Studio 6 build log\n"
    "*.plg\n"
    "\n"
    "# Visual Studio 6 workspace options file\n"
    "*.opt\n"
    "\n"
    "# Visual Studio 6 auto-generated workspace file (contains which files were open etc.)\n"
    "*.vbw\n"
    "\n"
    "# Visual Studio 6 workspace and project file (working project files containing files to include in project)\n"
    "*.dsw\n"
    "*.dsp\n"
    "\n"
    "# Visual Studio LightSwitch build output\n"
    "**/*.HTMLClient/GeneratedArtifacts\n"
    "**/*.DesktopClient/GeneratedArtifacts\n"
    "**/*.DesktopClient/ModelManifest.xml\n"
    "**/*.Server/GeneratedArtifacts\n"
    "**/*.Server/ModelManifest.xml\n"
    "_Pvt_Extensions\n"
    "\n"
    "# Paket dependency manager\n"
    "**/.paket/paket.exe\n"
    "paket-files/\n"
    "\n"
    "# FAKE - F# Make\n"
    "**/.fake/\n"
    "\n"
    "# CodeRush personal settings\n"
    "**/.cr/personal\n"
    "\n"
    "# Python Tools for Visual Studio (PTVS)\n"
    "**/__pycache__/\n"
    "*.pyc\n"
    "\n"
    "# Cake - Uncomment if you are using it\n"
    "#tools/**\n"
    "#!tools/packages.config\n"
    "\n"
    "# Tabs Studio\n"
    "*.tss\n"
    "\n"
    "# Telerik's JustMock configuration file\n"
    "*.jmconfig\n"
    "\n"
    "# BizTalk build output\n"
    "*.btp.cs\n"
    "*.btm.cs\n"
    "*.odx.cs\n"
    "*.xsd.cs\n"
    "\n"
    "# OpenCover UI analysis results\n"
    "OpenCover/\n"
    "\n"
    "# Azure Stream Analytics local run output\n"
    "ASALocalRun/\n"
    "\n"
    "# MSBuild Binary and Structured Log\n"
    "*.binlog\n"
    "MSBuild_Logs/\n"
    "\n"
    "# AWS SAM Build and Temporary Artifacts folder\n"
    ".aws-sam\n"
    "\n"
    "# NVidia Nsight GPU debugger configuration file\n"
    "*.nvuser\n"
    "\n"
    "# MFractors (Xamarin productivity tool) working folder\n"
    "**/.mfractor/\n"
    "\n"
    "# Local History for Visual Studio\n"
    "**/.localhistory/\n"
    "\n"
    "# Visual Studio History (VSHistory) files\n"
    ".vshistory/\n"
    "\n"
    "# BeatPulse healthcheck temp database\n"
    "healthchecksdb\n"
    "\n"
    "# Backup folder for Package Reference Convert tool in Visual Studio 2017\n"
    "MigrationBackup/\n"
    "\n"
    "# Ionide (cross platform F# VS Code tools) working folder\n"
    "**/.ionide/\n"
    "\n"
    "# Fody - auto-generated XML schema\n"
    "FodyWeavers.xsd\n"
    "\n"
    "# VS Code files for those working on multiple tools\n"
    ".vscode/*\n"
    "!.vscode/settings.json\n"
    "!.vscode/tasks.json\n"
    "!.vscode/launch.json\n"
    "!.vscode/extensions.json\n"
    "!.vscode/*.code-snippets\n"
    "\n"
    "# Local History for Visual Studio Code\n"
    ".history/\n"
    "\n"
    "# Built Visual Studio Code Extensions\n"
    "*.vsix\n"
    "\n"
    "# Windows Installer files from build outputs\n"
    "*.cab\n"
    "*.msi\n"
    "*.msix\n"
    "*.msixbundle\n"
    "*.msm\n"
    "*.msp\n"
    "\n"
    "# Official VS Code C# Dev Kit Extension exclusion\n"
    "#*.lscache\n";

// Visual Studio's .gitattributes, without its commented out examples.
static const char git_publish_gitattributes_text[] =
    "###############################################################################\n"
    "# Set default behavior to automatically normalize line endings.\n"
    "###############################################################################\n"
    "* text=auto\n"
    "\n"
    "###############################################################################\n"
    "# Set the merge driver for project and solution files\n"
    "###############################################################################\n"
    "*.sln       merge=binary\n"
    "*.csproj    merge=binary\n"
    "*.vbproj    merge=binary\n"
    "*.vcxproj   merge=binary\n"
    "*.vcproj    merge=binary\n"
    "*.dbproj    merge=binary\n"
    "*.fsproj    merge=binary\n"
    "*.lsproj    merge=binary\n"
    "*.wixproj   merge=binary\n"
    "*.modelproj merge=binary\n"
    "*.sqlproj   merge=binary\n"
    "*.wwaproj   merge=binary\n"
    "\n"
    "###############################################################################\n"
    "# Behavior for image files\n"
    "###############################################################################\n"
    "*.jpg   binary\n"
    "*.png   binary\n"
    "*.gif   binary\n";

String git_publish_gitignore(void) {
    return STR(git_publish_gitignore_text);
}

String git_publish_gitattributes(void) {
    return STR(git_publish_gitattributes_text);
}

// ---------------------------------------------------------------------------
// Git's credentials.

u32 git_publish_credential_input(String account, char* out, u32 capacity) {
    if (!capacity) return 0;
    out[0] = 0;
    if (account.len && !git_publish_login_usable(account)) return 0;
    int n = account.len ? snprintf(out, capacity, "protocol=https\nhost=github.com\nusername=%.*s\n\n", (int)account.len,
                                   account.data)
                        : snprintf(out, capacity, "protocol=https\nhost=github.com\n\n");
    if (n <= 0 || (u32)n >= capacity) {
        out[0] = 0;
        return 0;
    }
    return (u32)n;
}

u32 git_publish_credential_token(String output, char* out, u32 capacity) {
    if (!capacity) return 0;
    out[0] = 0;
    String rest = output, line;
    while (str_next_token(&rest, '\n', &line)) {
        if (line.len && line.data[line.len - 1] == '\r') --line.len;
        if (!str_starts_with(line, STR("password="))) continue;
        String token = str_skip(line, 9);
        if (!token.len || token.len >= capacity) return 0;
        // GitHub's tokens are letters, digits and '_' (ghp_, gho_, github_pat_ ...).
        for (u32 i = 0; i < token.len; ++i) {
            char c = token.data[i];
            b32 ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
            if (!ok) return 0;
        }
        memcpy(out, token.data, token.len);
        out[token.len] = 0;
        return token.len;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// GitHub's API.

static b32 git_publish_put(char* out, u32 capacity, u32* at, String text) {
    if ((u64)*at + text.len + 1 > capacity) return 0;
    if (text.len) memcpy(out + *at, text.data, text.len);
    *at += text.len;
    out[*at] = 0;
    return 1;
}

// A JSON string: quotes and backslashes escaped (the fields have no control
// characters; UTF-8 passes as it is).
static b32 git_publish_put_string(char* out, u32 capacity, u32* at, String text) {
    if (!git_publish_put(out, capacity, at, STR("\""))) return 0;
    for (u32 i = 0; i < text.len; ++i) {
        char c = text.data[i];
        if ((u8)c < 0x20) return 0;
        if ((c == '"' || c == '\\') && !git_publish_put(out, capacity, at, STR("\\"))) return 0;
        if (!git_publish_put(out, capacity, at, str_make(&c, 1))) return 0;
    }
    return git_publish_put(out, capacity, at, STR("\""));
}

u32 git_publish_json(const GitPublish* p, char* out, u32 capacity) {
    if (!capacity) return 0;
    u32 at = 0;
    out[0] = 0;
    String name = str_make(p->name, MIN(p->name_len, (u32)sizeof(p->name)));
    String description = str_make(p->description, MIN(p->description_len, (u32)sizeof(p->description)));
    b32 ok = git_publish_put(out, capacity, &at, STR("{\"name\":")) && git_publish_put_string(out, capacity, &at, name) &&
             git_publish_put(out, capacity, &at, STR(",\"description\":")) &&
             git_publish_put_string(out, capacity, &at, description) &&
             git_publish_put(out, capacity, &at, p->is_private ? STR(",\"private\":true}") : STR(",\"private\":false}"));
    if (!ok) {
        out[0] = 0;
        return 0;
    }
    return at;
}

static b32 git_publish_string(Arena* arena, JsonValue object, String name, String* out) {
    JsonValue v;
    memset(&v, 0, sizeof(v));
    *out = str_make("", 0);
    return json_member(object, name, &v) && v.kind == JSON_STRING && json_string(arena, v, out);
}

// A URL Git and the user can be given: https on github.com, no spaces,
// quotes or control characters.
static b32 git_publish_url_usable(String url, String suffix) {
    if (!str_starts_with(url, STR("https://github.com/")) || url.len <= 19 || url.len >= 1024) return 0;
    if (suffix.len && !str_ends_with_nocase(url, suffix)) return 0;
    for (u32 i = 0; i < url.len; ++i) {
        u8 c = (u8)url.data[i];
        if (c <= 0x20 || c == 0x7F || c == '"' || c == '\\') return 0;
    }
    return 1;
}

static void git_publish_copy(char* out, u32 capacity, String text) {
    if (!capacity) return;
    u32 n = MIN(text.len, capacity - 1);
    if (n) memcpy(out, text.data, n);
    out[n] = 0;
}

b32 git_publish_response(Arena* arena, u32 status, String body, char* url, u32 url_capacity, char* web,
                         u32 web_capacity, char* message, u32 message_capacity) {
    git_publish_copy(url, url_capacity, STR(""));
    git_publish_copy(web, web_capacity, STR(""));
    git_publish_copy(message, message_capacity, STR(""));
    ArenaMark mark = arena_mark(arena);
    JsonValue root;
    memset(&root, 0, sizeof(root));
    b32 object = json_parse(body, &root) && root.kind == JSON_OBJECT;
    if (status == 201) {
        String clone = str_make("", 0), page = str_make("", 0);
        b32 ok = object && git_publish_string(arena, root, STR("clone_url"), &clone) &&
                 git_publish_url_usable(clone, STR(".git")) && clone.len < url_capacity;
        if (ok && git_publish_string(arena, root, STR("html_url"), &page) && git_publish_url_usable(page, STR(""))) {
            git_publish_copy(web, web_capacity, page);
        }
        if (ok) git_publish_copy(url, url_capacity, clone);
        else git_publish_copy(message, message_capacity, STR("GitHub's answer could not be read."));
        arena_restore(mark);
        return ok;
    }
    // GitHub's own words: "message", and the first error's "message"
    // ("name already exists on this account").
    String said = str_make("", 0), detail = str_make("", 0);
    if (object) {
        git_publish_string(arena, root, STR("message"), &said);
        JsonValue errors, first;
        memset(&errors, 0, sizeof(errors));
        memset(&first, 0, sizeof(first));
        u32 cursor = 0;
        if (json_member(root, STR("errors"), &errors) && errors.kind == JSON_ARRAY && json_next(errors, &cursor, &first)) {
            if (first.kind == JSON_OBJECT) git_publish_string(arena, first, STR("message"), &detail);
            else if (first.kind == JSON_STRING) json_string(arena, first, &detail);
        }
    }
    const char* why = status == 401   ? "GitHub did not accept the sign-in: sign in to GitHub again (Git menu)."
                      : status == 403 ? "GitHub refused: the sign-in may not be allowed to make repositories."
                      : status == 422 ? "GitHub could not make the repository."
                      : status == 0   ? "GitHub could not be reached (or curl.exe is missing)."
                                      : "GitHub could not make the repository.";
    char text[512];
    int n;
    if (detail.len) n = snprintf(text, sizeof(text), "%s %.*s.", why, (int)MIN(detail.len, 300u), detail.data);
    else if (said.len && status != 0) n = snprintf(text, sizeof(text), "%s (%.*s)", why, (int)MIN(said.len, 300u), said.data);
    else n = snprintf(text, sizeof(text), "%s", why);
    // GitHub's text is shown: no control characters get through.
    u32 len = (u32)MIN(MAX(n, 0), (int)sizeof(text) - 1);
    for (u32 i = 0; i < len; ++i) {
        if ((u8)text[i] < 0x20 || text[i] == 0x7F) text[i] = ' ';
    }
    git_publish_copy(message, message_capacity, str_make(text, len));
    arena_restore(mark);
    return 0;
}
