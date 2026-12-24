//============================================================================
// Name        : PGSSPlayer.cpp
// Author      : AClarkson
// Copyright   : Your copyright notice
// Description : The entry point of the PGSS engine.
//
//   1. parse the command line into an EngineOptions,
//   2. bring up the Vulkan engine (VKGraphics::Init),
//   3. embed the minimal CPython 3.14 runtime that was built into deps/python,
//   4. import the game script (src/PGSSMain.py by default) and hand control to
//      PStart(), which runs one frame at a time until the window is closed, the
//      script asks to quit or --max-frames frames have been drawn.
//
// The engine is started *before* Python is initialised: a script must not be
// able to run (and crash) before the renderer is up, and PGSS.cpp expects
// VKGraphics::GetInstance() to be ready the moment `import PGSS` executes.
//============================================================================

#include <Python.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include "PGSSEnums.h"
#include "PGSS.h"
#include "Util.hpp"
#include "VKGraphics.hpp"

using namespace PGSS;

namespace {

/* ------------------------------------------------------------------------ */
/* Asset and interpreter locations                                            */
/* ------------------------------------------------------------------------ */

/* Relative asset paths ("resource/2.png") are looked up in every one of these,
 * so that the engine can be started from the project directory, from build/ or
 * from an installed prefix. */
void AddDefaultSearchRoots() {
    char cwd[4096];
    if (getcwd(cwd, sizeof(cwd)) != nullptr) {
        Util::AddSearchRoot(cwd);
    }
    const std::string exeDir = Util::ExecutableDir();
    if (!exeDir.empty()) {
        Util::AddSearchRoot(exeDir);
        Util::AddSearchRoot(exeDir + "/..");
        Util::AddSearchRoot(exeDir + "/../..");
    }
}

/* The pruned CPython we build with scripts/setup_python.sh.  CPython locates its
 * standard library relative to the *executable*, and ours sits in build/, so the
 * player tells the interpreter where its home is. */
std::string FindInterpreterHome() {
    const char *fromEnv = getenv("PYTHONHOME");
    if (fromEnv != nullptr && *fromEnv != '\0') {
        return fromEnv;
    }
    const std::string exeDir = Util::ExecutableDir();
    const char *markers[] = { "/lib/python3.14/encodings/__init__.py" };
    std::vector<std::string> candidates;
    if (!exeDir.empty()) {
        candidates.push_back(exeDir + "/../deps/python");
        candidates.push_back(exeDir + "/../../deps/python");
        candidates.push_back(exeDir + "/..");
    }
    candidates.push_back("./deps/python");

    for (const std::string &candidate : candidates) {
        for (const char *marker : markers) {
            if (Util::FileExists(candidate + marker)) {
                return candidate;
            }
        }
    }
    return "";   // let CPython work out its own prefix (PYTHONHOME/PYTHONPATH set)
}

/* sys.path entries that make `import src.PGSSLinker` work: the search roots. */
void AddModuleSearchPaths() {
    PyObject *sys = PyImport_ImportModule("sys");
    if (sys == nullptr) {
        return;
    }
    PyObject *path = PyObject_GetAttrString(sys, "path");
    if (path == nullptr || !PyList_Check(path)) {
        Py_XDECREF(path);
        Py_DECREF(sys);
        return;
    }
    const std::vector<std::string> &roots = Util::SearchRoots();
    for (size_t i = roots.size(); i > 0; --i) {   // reverse: insert at 0 keeps order
        const std::string &root = roots[i - 1];
        PyObject *entry = PyUnicode_DecodeFSDefault(root.c_str());
        if (entry != nullptr) {
            PyList_Insert(path, 0, entry);
            Py_DECREF(entry);
        }
    }
    Py_DECREF(path);
    Py_DECREF(sys);
}

/* ------------------------------------------------------------------------ */
/* Game script import                                                         */
/* ------------------------------------------------------------------------ */

/* "src/PGSSMain.py" -> "src.PGSSMain" when the file lies under one of the search
 * roots (so that the package name is what a traceback should show); otherwise
 * the directory of the file is added to sys.path and the bare file stem is used.
 * An argument that is not a .py file is taken as a module name verbatim. */
std::string ModuleNameForScript(const std::string &requested, bool *ok) {
    *ok = true;
    if (Util::FileExtension(requested) != "py") {
        return requested;                       // e.g. "src.PGSSMain"
    }
    const std::string path = Util::ResolvePath(requested);
    if (!Util::FileExists(path)) {
        std::cerr << "PGSSPlayer: cannot find the game script '" << requested << "'" << std::endl;
        *ok = false;
        return "";
    }
    /* On Windows the resolved path and the search roots come back with '\'
     * separators (std::filesystem::path::string() is native there), while the
     * prefix matching and the module-name derivation below are written for '/'.
     * Work off a '/'-normalised copy so both platforms agree; the filesystem
     * keeps accepting either spelling. */
    std::string slashes = path;
    std::replace(slashes.begin(), slashes.end(), '\\', '/');
    for (const std::string &root : Util::SearchRoots()) {
        if (root.empty()) {
            continue;
        }
        std::string prefix = root;
        std::replace(prefix.begin(), prefix.end(), '\\', '/');
        prefix += "/";
        if (slashes.size() > prefix.size() && slashes.compare(0, prefix.size(), prefix) == 0) {
            std::string relative = slashes.substr(prefix.size());
            /* "pkg/__init__.py" imports as "pkg". */
            if (relative.size() > 12 && relative.compare(relative.size() - 12, 12, "/__init__.py") == 0) {
                relative.resize(relative.size() - 12);
            }
            if (relative.size() > 3 && relative.compare(relative.size() - 3, 3, ".py") == 0) {
                relative.resize(relative.size() - 3);
            }
            for (char &c : relative) {
                if (c == '/') {
                    c = '.';
                }
            }
            return relative;
        }
    }
    /* Outside every search root: make the file's own directory importable.
     * The sys.path entry keeps the native spelling, so split on either slash. */
    const size_t slash = path.find_last_of("/\\");
    if (slash != std::string::npos) {
        PyObject *sys = PyImport_ImportModule("sys");
        PyObject *pathList = sys ? PyObject_GetAttrString(sys, "path") : nullptr;
        if (pathList != nullptr && PyList_Check(pathList)) {
            PyObject *entry = PyUnicode_DecodeFSDefault(path.substr(0, slash).c_str());
            if (entry != nullptr) {
                PyList_Insert(pathList, 0, entry);
                Py_DECREF(entry);
            }
        }
        Py_XDECREF(pathList);
        Py_XDECREF(sys);
        std::string stem = path.substr(slash + 1);
        if (stem.size() > 3) {
            stem.resize(stem.size() - 3);
        }
        return stem;
    }
    *ok = false;
    return "";
}

/* ------------------------------------------------------------------------ */
/* Interpreter start up diagnostics                                           */
/* ------------------------------------------------------------------------ */

/* A PyStatus carries the name of the function that failed plus a message; print
 * all of it, because "the interpreter did not start" alone never explains why. */
void ReportPyStatus(const PyStatus &status) {
    std::cerr << "PGSSPlayer: the embedded Python runtime refused to start";
    if (status.func != nullptr) {
        std::cerr << " (in " << status.func << ")";
    }
    if (status.err_msg != nullptr) {
        std::cerr << ": " << status.err_msg;
    }
    std::cerr << std::endl;
}

/* ------------------------------------------------------------------------ */
/* Command line                                                               */
/* ------------------------------------------------------------------------ */

void PrintUsage(const char *argv0) {
    std::cout
        << "Usage: " << argv0 << " [options] [script]\n"
        << "\n"
        << "  script                 a Python game script (default: src/PGSSMain.py);\n"
        << "                         a path below the project directory or a dotted module name\n"
        << "\n"
        << "  --script PATH          same as giving the script as the first argument\n"
        << "  --width N, --height N  window size in pixels (default " << PG_WINDOW_WIDTH << "x" << PG_WINDOW_HEIGHT << ")\n"
        << "  --title TEXT           window title (default \"PGSS\")\n"
        << "  --fps N                frame rate cap, 0 turns it off (default 60)\n"
        << "  --max-frames N         stop after N frames (default: run until the window is closed)\n"
        << "  --screenshot PATH      save a PNG of a frame to PATH\n"
        << "  --screenshot-frame N   which frame to save: -1 is the last one (default)\n"
        << "  --hidden               create the window without showing it\n"
        << "  --no-audio             do not touch the sound system\n"
        << "  --no-validation        do not load the Vulkan validation layer\n"
        << "  --verbose N            0 = errors, 1 = default, 2 = every step (default 1)\n"
        << "  -h, --help             this text\n";
}

} // namespace

int main(int argc, char *argv[]) {
    EngineOptions options;
    std::string script = "src/PGSSMain.py";

    AddDefaultSearchRoots();
    if (const char *level = getenv("PGSS_VERBOSE")) {
        Util::verbosity = atoi(level);
    }

    for (int i = 1; i < argc; ++i) {
        const std::string argument = argv[i];
        auto nextValue = [&](const char *what) -> const char * {
            if (i + 1 >= argc) {
                std::cerr << "PGSSPlayer: " << what << " needs a value" << std::endl;
                exit(2);
            }
            return argv[++i];
        };

        if (argument == "-h" || argument == "--help") {
            PrintUsage(argv[0]);
            return 0;
        } else if (argument == "--script") {
            script = nextValue("--script");
        } else if (argument == "--width") {
            options.width = atoi(nextValue("--width"));
        } else if (argument == "--height") {
            options.height = atoi(nextValue("--height"));
        } else if (argument == "--title") {
            options.title = nextValue("--title");
        } else if (argument == "--fps") {
            options.fpsLimit = atoi(nextValue("--fps"));
        } else if (argument == "--max-frames") {
            options.maxFrames = atoi(nextValue("--max-frames"));
        } else if (argument == "--screenshot") {
            options.screenshotPath = nextValue("--screenshot");
        } else if (argument == "--screenshot-frame") {
            options.screenshotFrame = atoi(nextValue("--screenshot-frame"));
        } else if (argument == "--hidden") {
            options.hiddenWindow = true;
        } else if (argument == "--no-audio") {
            options.noAudio = true;
        } else if (argument == "--no-validation") {
            options.validation = false;
        } else if (argument == "--validation") {
            options.validation = true;
        } else if (argument == "--verbose") {
            Util::verbosity = atoi(nextValue("--verbose"));
        } else if (!argument.empty() && argument[0] == '-') {
            std::cerr << "PGSSPlayer: unknown option '" << argument << "' (try --help)" << std::endl;
            return 2;
        } else {
            script = argument;   // the first free-standing argument is the script
        }
    }

    /* ---- 1. the engine ---- */
    VKGraphics &engine = VKGraphics::GetInstance();
    const int initResult = engine.Init(options);
    if (initResult != PG_ERR_OK) {
        std::cerr << "PGSSPlayer: could not start the engine (error " << initResult << ")" << std::endl;
        return initResult == PG_ERR_CANNOT_INIT_GL ? 3 : initResult;
    }

    /* ---- 2. the embedded interpreter ---- */
    Util::Log(2, "player: registering the PGSS extension module");
    PyImport_AppendInittab("PGSS", &PyInit_PGSS);

    PyConfig config;
    PyConfig_InitPythonConfig(&config);
    config.parse_argv = 0;                 // sys.argv comes from the engine, not from C argv
    config.configure_c_stdio = 0;          // leave the terminal alone
    config.write_bytecode = 0;             // the scripts live next to the sources; no __pycache__ spam

    /* Strings that the interpreter needs *before* it exists have to be installed
     * with the PyConfig_Set* helpers: they allocate with PyMem_RawMalloc and
     * decode with the C locale.  (Using PyUnicode_DecodeFSDefault() here would
     * be a bug: the string API needs an interpreter that is already running.)
     * PyConfig_Clear() releases everything these helpers allocate, so the player
     * must not free the strings itself. */
    const std::string interpreterHome = FindInterpreterHome();
    PyStatus status = PyConfig_SetBytesString(&config, &config.program_name, argv[0]);
    if (!PyStatus_Exception(status) && !interpreterHome.empty()) {
        /* "the interpreter lives here", not "the executable does": the pruned
         * CPython sits in deps/python while the player sits in build/. */
        status = PyConfig_SetBytesString(&config, &config.home, interpreterHome.c_str());
    }
    if (PyStatus_Exception(status)) {
        PyConfig_Clear(&config);
        ReportPyStatus(status);
        engine.Shutdown();
        return 4;
    }

    Util::Log(2, "player: initialising the interpreter (home '%s')",
              interpreterHome.empty() ? "<autodetected from the executable>" : interpreterHome.c_str());
    status = Py_InitializeFromConfig(&config);
    PyConfig_Clear(&config);
    if (PyStatus_Exception(status)) {
        ReportPyStatus(status);
        engine.Shutdown();
        return 4;
    }
    atexit(PExit);
    Util::Log(2, "player: interpreter initialised");

    AddModuleSearchPaths();

    /* ---- 3. the game script ---- */
    bool ok = false;
    const std::string moduleName = ModuleNameForScript(script, &ok);
    if (!ok || moduleName.empty()) {
        engine.Shutdown();
        return 5;
    }
    Util::Log(2, "player: interpreter home '%s', script module '%s'",
              interpreterHome.empty() ? "<auto>" : interpreterHome.c_str(), moduleName.c_str());

    int exitCode = 0;
    PyObject *module = PyImport_ImportModule(moduleName.c_str());
    if (module == nullptr) {
        std::cerr << "PGSSPlayer: failed to import '" << moduleName << "'" << std::endl;
        /* The window is already up: show the traceback in it instead of only on
         * the terminal, and freeze it there until the window is closed. */
        PErrorScreen(("PGSSPlayer: failed to import '" + moduleName + "'.").c_str());
        exitCode = 6;
    } else {
        PyObject *entry = PyObject_GetAttrString(module, "main");
        if (entry == nullptr || !PyCallable_Check(entry)) {
            std::cerr << "PGSSPlayer: module '" << moduleName << "' has no callable main()" << std::endl;
            PErrorScreen(("PGSSPlayer: module '" + moduleName +
                          "' has no callable main().").c_str());
            exitCode = 7;
        } else {
            PyObject *arguments = PyTuple_New(0);
            Util::Log(2, "player: handing control to the script's main()");
            PStart(argc, argv, entry, arguments);
            Util::Log(2, "player: the frame loop ended (script exit code %d)", PExitCode());
            Py_XDECREF(arguments);
            exitCode = PExitCode();
        }
        Py_XDECREF(entry);
        Py_DECREF(module);
    }

    /* ---- 4. tear everything down ---- */
    engine.Shutdown();
    Util::Log(2, "player: engine shut down");

    Util::Log(2, "player: finalising the interpreter");
    Py_FinalizeEx();
    Util::Log(2, "player: interpreter finalised");
    return exitCode;
}
