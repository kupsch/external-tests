// Tests BPatch::addAnalysisExcludePattern.  An excluded object is not
// analyzed up front; its functions are parsed one at a time when asked for.
// Each scenario is one way Dyninst can take on an object.  On ppc64 the tests
// also cover the TOC handling for an excluded object.
//
//   exclusion_test               run every scenario
//   exclusion_test <scenario>    run one scenario (ctest runs one per test)
//
//   create       processCreate
//   attach       processAttach to a running process; a pattern that matches
//                the runtime library must be ignored
//   dlopen       two libraries dlopen'd after attach, one matching the
//                pattern
//   rewrite      openBinary with dependencies; instrument the executable
//   rewrite-dep  the same, but instrument a function in the excluded library
//   reopen       open one library three times: as an excluded dependency,
//                named directly to openBinary, and as a dependency again
//                after the patterns are cleared
//   callee       a call in a function parsed on demand names its callee
//
// create, attach and dlopen need a live process.  The others only read and
// write files.
//
// Each scenario runs twice, as a baseline and with the libraries excluded,
// and both runs must give the same answers.  A rewritten binary is also run,
// and its output must match.  Each run gets its own directory with fresh
// copies of the libraries, because rewriting with dependencies changes the
// libraries in place.
//
// The checks compare return values: what they test isn't visible through the
// API.  Every function in libtoc.so reads global data, so on ppc64 a call into
// it needs the right TOC pointer (r2).  If Dyninst gets the TOC base of an
// object wrong, the call returns the wrong value.

#include "BPatch.h"
#include "BPatch_process.h"
#include "BPatch_binaryEdit.h"
#include "BPatch_image.h"
#include "BPatch_object.h"
#include "BPatch_module.h"
#include "BPatch_function.h"
#include "BPatch_point.h"
#include "BPatch_snippet.h"

#include "CFG.h"
#include "CodeObject.h"
#include "Function.h"
#include "Symbol.h"
#include "Symtab.h"

#include "dyninst_test_skip.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef ARTIFACT_DIR
#define ARTIFACT_DIR "."
#endif

#ifndef DYNINST_ENABLE_DYNAMIC_TESTS
#define DYNINST_ENABLE_DYNAMIC_TESTS 1
#endif


enum ExitCode : int
{
    Pass = 0,
    Fail = 1,                       // a check failed
    SetupError = 2,                 // a bad argument or environment
    Skipped = skipped_exit_code     // no live process (dynamic tests off)
};


enum class Scenario
{
    Create,
    Attach,
    Dlopen,
    Rewrite,
    RewriteDep,
    Reopen,
    Callee
};


struct ScenarioInfo
{
    const char *name;
    Scenario scenario;
    bool live;    // drives a live process
};


// In the order they run.
static const ScenarioInfo scenarios[]{
    { "create", Scenario::Create, true },
    { "attach", Scenario::Attach, true },
    { "dlopen", Scenario::Dlopen, true },
    { "rewrite", Scenario::Rewrite, false },
    { "rewrite-dep", Scenario::RewriteDep, false },
    { "reopen", Scenario::Reopen, false },
    { "callee", Scenario::Callee, false },
};


static const ScenarioInfo *findScenario(const std::string &name)
{
    for (auto const &s : scenarios)  {
        if (name == s.name)
            return &s;
    }
    return nullptr;
}


// Arguments named for what they mean.
constexpr bool withDependencies{true};
constexpr bool includeUninstrumentable{true};
constexpr bool continueRunning{true};

// An excluded library holds about two hundred functions and well over a
// thousand blocks.  The margins keep a few blocks of difference from passing
// for a real exclusion.
constexpr size_t minFunctionsSaved{100};
constexpr size_t minBlocksSaved{500};

// How far the count of functions found by parsing may differ between two
// runs.  It isn't the same from run to run; see where it is checked.
constexpr size_t maxDiscoveredDrift{25};


struct Tally
{
    int checks{0};
    int failures{0};

    void check(bool ok, const std::string &what)
    {
        record(ok);
        std::printf("    %-52s %s\n", what.c_str(), ok ? "ok" : "FAIL");
    }

    void checkVal(long got, long want, const std::string &what)
    {
        bool ok{got == want};
        record(ok);
        std::printf("    %-52s %s", what.c_str(), ok ? "ok" : "FAIL");
        if (!ok)  {
            std::printf("  (got %#lx, want %#lx)",
                        static_cast<unsigned long>(got),
                        static_cast<unsigned long>(want));
        }
        std::printf("\n");
    }

    // A count compared between the two runs, with both numbers on failure.
    void checkCount(bool ok, const std::string &what, size_t baseline,
                    size_t excluded)
    {
        record(ok);
        std::printf("    %-52s %s", what.c_str(), ok ? "ok" : "FAIL");
        if (!ok)  {
            long delta{static_cast<long>(excluded)
                       - static_cast<long>(baseline)};
            std::printf("  (baseline %zu, excluded %zu, delta %+ld)",
                        baseline, excluded, delta);
        }
        std::printf("\n");
    }

    void add(const Tally &other)
    {
        checks += other.checks;
        failures += other.failures;
    }

private:
    void record(bool ok)
    {
        checks++;
        if (!ok)
            failures++;
    }
};


static double nowSeconds()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec)
           + static_cast<double>(ts.tv_nsec) / 1e9;
}


static std::string baseName(const std::string &path)
{
    size_t slash{path.rfind('/')};
    return slash == std::string::npos ? path : path.substr(slash + 1);
}


// The directory of DYNINSTAPI_RT_LIB, or "" if it isn't set.
static std::string runtimeDir()
{
    const char *rt{getenv("DYNINSTAPI_RT_LIB")};
    if (rt == nullptr)
        return "";
    std::string dir{rt};
    size_t slash{dir.rfind('/')};
    return slash == std::string::npos ? "" : dir.substr(0, slash);
}


// ------------------------------------------------------------------ helpers


static BPatch_object *findObj(BPatch_image *img, const char *frag)
{
    std::vector<BPatch_object *> objs;
    img->getObjects(objs);
    for (auto *obj : objs)  {
        if (obj->name().find(frag) != std::string::npos)
            return obj;
    }
    return nullptr;
}


// How many functions of the object have a CFG.  An excluded object has none
// until a function is asked for by name.
static size_t funcCount(BPatch_object *o)
{
    std::vector<BPatch_module *> mods;
    o->modules(mods);
    size_t n{0};
    for (auto *mod : mods)  {
        std::vector<BPatch_function *> p;
        mod->getProcedures(p, includeUninstrumentable);
        n += p.size();
    }
    return n;
}


// Where functions came from.
struct FunctionCounts
{
    size_t fromSymtab{0};   // named by the binary's symbol table
    size_t discovered{0};   // found by parsing
    size_t userAdded{0};    // added through ParseAPI CFG modification
    size_t total{0};
};


struct AnalysisTotals
{
    FunctionCounts present;     // in the symbol tables
    FunctionCounts analyzed;    // with a CFG
    size_t blocksAnalyzed{0};
};


// A function Dyninst adds itself keeps the symbol index -1 that
// Symtab::createFunction gives it, so a symbol with an index comes from the
// binary.
static bool fromElfSymtab(Dyninst::SymtabAPI::Function *func)
{
    if (func == nullptr)
        return false;
    std::vector<Dyninst::SymtabAPI::Symbol *> syms;
    if (!func->getSymbols(syms))
        return false;
    for (auto *sym : syms)  {
        if (sym->getIndex() >= 0)
            return true;
    }
    return false;
}


static void countPresent(FunctionCounts &counts, bool fromSymtab)
{
    counts.total++;
    if (fromSymtab)
        counts.fromSymtab++;
    else
        counts.discovered++;
}


// HINT is a function from the symbol table, and ONDEMAND one a caller asked
// for by name, so also from the symbol table.  The rest parsing found.
static void countAnalyzed(FunctionCounts &counts,
                          Dyninst::ParseAPI::FuncSource src)
{
    counts.total++;
    switch (src)  {
    case Dyninst::ParseAPI::HINT:
    case Dyninst::ParseAPI::ONDEMAND:
        counts.fromSymtab++;
        break;
    case Dyninst::ParseAPI::MODIFICATION:
        counts.userAdded++;
        break;
    default:
        counts.discovered++;
        break;
    }
}


// What Dyninst has analyzed across every object, and what the symbol tables
// hold.  Reading a CodeObject's function list doesn't parse anything.
static AnalysisTotals analysisTotals(BPatch_image *img)
{
    AnalysisTotals totals;
    std::vector<BPatch_object *> objs;
    img->getObjects(objs);

    for (auto *obj : objs)  {
        Dyninst::SymtabAPI::Symtab *sym{Dyninst::SymtabAPI::convert(obj)};
        if (sym != nullptr)  {
            for (auto *func : sym->getAllFunctionsRef())
                countPresent(totals.present, fromElfSymtab(func));
        }

        Dyninst::ParseAPI::CodeObject *co{Dyninst::ParseAPI::convert(obj)};
        if (co == nullptr)
            continue;
        for (auto *func : co->funcs())  {
            countAnalyzed(totals.analyzed, func->src());
            totals.blocksAnalyzed += func->num_blocks();
        }
    }
    return totals;
}


// Every function in the symbol tables, one line each, so that a failed count
// comparison can say which function differs.
static void recordPresentNames(BPatch_image *img)
{
    std::vector<std::string> lines;
    std::vector<BPatch_object *> objs;
    img->getObjects(objs);
    for (auto *obj : objs)  {
        Dyninst::SymtabAPI::Symtab *sym{Dyninst::SymtabAPI::convert(obj)};
        if (sym == nullptr)
            continue;
        std::string base{baseName(obj->pathName())};
        for (auto *func : sym->getAllFunctionsRef())  {
            char addr[32];
            std::snprintf(addr, sizeof addr, "%lx",
                          static_cast<unsigned long>(func->getOffset()));
            lines.push_back(base + "\t" + addr + "\t"
                            + (fromElfSymtab(func) ? "elf" : "other") + "\t"
                            + func->getName());
        }
    }
    std::sort(lines.begin(), lines.end());
    std::ofstream out("present.txt");
    for (auto const &l : lines)
        out << l << "\n";
}


// The worker writes its counts in its own directory for the parent to
// compare.
static void recordAnalysisTotals(BPatch_image *img)
{
    recordPresentNames(img);
    AnalysisTotals totals{analysisTotals(img)};
    std::ofstream out("totals.txt");
    out << totals.present.fromSymtab << " "
        << totals.present.discovered << " "
        << totals.present.userAdded << " "
        << totals.present.total << " "
        << totals.analyzed.fromSymtab << " "
        << totals.analyzed.discovered << " "
        << totals.analyzed.userAdded << " "
        << totals.analyzed.total << " "
        << totals.blocksAnalyzed << "\n";
}


static bool readAnalysisTotals(const std::string &dir, AnalysisTotals &totals)
{
    std::ifstream in(dir + "/totals.txt");
    in >> totals.present.fromSymtab >> totals.present.discovered
       >> totals.present.userAdded >> totals.present.total
       >> totals.analyzed.fromSymtab >> totals.analyzed.discovered
       >> totals.analyzed.userAdded >> totals.analyzed.total
       >> totals.blocksAnalyzed;
    return static_cast<bool>(in);
}


// One metric.  For the excluded run it also shows the change from the
// baseline.
static void reportMetric(const std::string &label, size_t value,
                         const size_t *baseline)
{
    if (baseline == nullptr)  {
        std::printf("    %-52s %9zu\n", label.c_str(), value);
        return;
    }
    long delta{static_cast<long>(value) - static_cast<long>(*baseline)};
    std::printf("    %-52s %9zu (delta: %+ld)\n", label.c_str(), value, delta);
}


static void reportCounts(const std::string &what, const FunctionCounts &counts,
                         const FunctionCounts *baseline)
{
    reportMetric(what + ": from symtab", counts.fromSymtab,
                 baseline ? &baseline->fromSymtab : nullptr);
    reportMetric(what + ": discovered", counts.discovered,
                 baseline ? &baseline->discovered : nullptr);
    reportMetric(what + ": user added", counts.userAdded,
                 baseline ? &baseline->userAdded : nullptr);
    reportMetric(what + ": total", counts.total,
                 baseline ? &baseline->total : nullptr);
}


static void reportTotals(const AnalysisTotals &totals,
                         const AnalysisTotals *baseline)
{
    reportCounts("functions present", totals.present,
                 baseline ? &baseline->present : nullptr);
    reportCounts("functions analyzed", totals.analyzed,
                 baseline ? &baseline->analyzed : nullptr);
    reportMetric("blocks analyzed", totals.blocksAnalyzed,
                 baseline ? &baseline->blocksAnalyzed : nullptr);
}


static BPatch_function *findOne(BPatch_image *img, const char *name)
{
    std::vector<BPatch_function *> f;
    img->findFunction(name, f);
    return f.empty() ? nullptr : f[0];
}


// The function of that name in obj, looked up through the image that holds
// obj.
static BPatch_function *findOneIn(BPatch_image *img, BPatch_object *obj,
                                  const char *name)
{
    std::vector<BPatch_function *> f;
    img->findFunction(name, f);
    for (auto *func : f)  {
        if (func->getModule()->getObject() == obj)
            return func;
    }
    return nullptr;
}


// Calls a function in the process.  On ppc64 Dyninst needs the TOC base of
// the function's object to set r2.
static void callAndCheck(Tally &t, BPatch_process *proc, BPatch_image *img,
                         const char *fname, long want, const char *what)
{
    BPatch_function *f{findOne(img, fname)};
    if (f == nullptr)  {
        t.check(false, what);
        return;
    }
    std::vector<BPatch_snippet *> noArgs;
    void *r{proc->oneTimeCode(BPatch_funcCallExpr(*f, noArgs))};
    t.checkVal(static_cast<long>(reinterpret_cast<intptr_t>(r)), want, what);
}


static pid_t spawn(const char *path, const char *mode)
{
    std::fflush(stdout);
    pid_t pid{fork()};
    if (pid == 0)  {
        execl(path, path, mode, static_cast<char *>(nullptr));
        _exit(127);
    }
    return pid;
}


static void stopAndReap(pid_t pid)
{
    kill(pid, SIGKILL);
    int status{0};
    waitpid(pid, &status, 0);
}


// ---------------------------------------------------------------- scenarios


static void sceneCreate(Tally &t, BPatch &bpatch, bool exclude)
{
    const char *av[]{ "./mutatee", nullptr };
    BPatch_process *proc{bpatch.processCreate("./mutatee", av)};
    t.check(proc != nullptr, "processCreate");
    if (proc == nullptr)
        return;
    BPatch_image *img{proc->getImage()};

    BPatch_object *lib{findObj(img, "libtoc")};
    t.check(lib != nullptr, "excluded library still present as an object");
    if (lib == nullptr)
        return;

    size_t n{funcCount(lib)};
    t.check(exclude ? (n == 0) : (n > 0),
            exclude ? "no CFG built up front" : "library parsed up front");

    // Here the runtime library is preloaded, so it arrives with the first
    // objects; on attach it arrives by dlopen.  Either way it is never
    // excluded.
    BPatch_object *rt{findObj(img, "dyninstAPI_RT")};
    t.check(rt != nullptr, "runtime library present (preloaded at startup)");
    if (rt != nullptr)  {
        t.check(funcCount(rt) > 0,
                "runtime analyzed despite matching pattern");
    }

    t.check(findOne(img, "toc_get") != nullptr, "toc_get found by name");
    callAndCheck(t, proc, img, "toc_get", 0x5EED,
                 "call toc_get() -- global via TOC");
    callAndCheck(t, proc, img, "toc_sum", 110,
                 "call toc_sum() -- table via TOC");

    // Instrumenting a function in the library relocates it.  On ppc64 its
    // global and local entry points must be linked, or it is relocated twice.
    BPatch_function *marker{findOne(img, "toc_marker")};
    t.check(marker != nullptr, "toc_marker found in the library");
    if (marker != nullptr)  {
        std::vector<BPatch_point *> *pts{marker->findPoint(BPatch_entry)};
        t.check(pts && !pts->empty(), "entry point inside the library");
        // A plain call: a variable would need findType(), which parses the
        // DWARF types.
        BPatch_function *tg{findOne(img, "toc_get")};
        if (pts && !pts->empty() && tg != nullptr)  {
            std::vector<BPatch_snippet *> noArgs;
            t.check(proc->insertSnippet(BPatch_funcCallExpr(*tg, noArgs),
                                        *pts) != nullptr,
                    "instrumented a function in the library");
        }
    }

    recordAnalysisTotals(img);

    proc->continueExecution();
    while (!proc->isTerminated())
        bpatch.waitForStatusChange();
    t.check(true, "mutatee ran to completion");
}


static void sceneAttach(Tally &t, BPatch &bpatch, bool exclude)
{
    pid_t pid{spawn("./mutatee", "wait")};
    usleep(400000);

    BPatch_process *proc{bpatch.processAttach(nullptr, pid)};
    t.check(proc != nullptr, "attached to a running process");
    if (proc == nullptr)  {
        stopAndReap(pid);
        return;
    }
    BPatch_image *img{proc->getImage()};

    BPatch_object *lib{findObj(img, "libtoc")};
    BPatch_object *rt{findObj(img, "dyninstAPI_RT")};
    t.check(lib != nullptr, "library present");
    t.check(rt != nullptr, "runtime library present (injected on attach)");

    if (lib != nullptr)  {
        size_t n{funcCount(lib)};
        t.check(exclude ? (n == 0) : (n > 0),
                exclude ? "no CFG built up front" : "library parsed up front");
    }
    // The runtime library is never excluded, even when a pattern matches it.
    if (rt != nullptr)  {
        t.check(funcCount(rt) > 0,
                "runtime analyzed despite matching pattern");
    }

    t.check(findOne(img, "toc_get") != nullptr, "toc_get found by name");
    callAndCheck(t, proc, img, "toc_get", 0x5EED,
                 "call toc_get() -- global via TOC");

    recordAnalysisTotals(img);

    proc->detach(continueRunning);
    stopAndReap(pid);
}


static void sceneDlopen(Tally &t, BPatch &bpatch, bool exclude)
{
    pid_t pid{spawn("./mutatee", "dlopen")};
    usleep(400000);

    BPatch_process *proc{bpatch.processAttach(nullptr, pid)};
    t.check(proc != nullptr, "attached to a running process");
    if (proc == nullptr)  {
        stopAndReap(pid);
        return;
    }
    BPatch_image *img{proc->getImage()};

    t.check(findObj(img, "libplugA") == nullptr,
            "plugins not yet loaded at attach time");

    proc->continueExecution();
    for (int i = 0; i < 300; i++)  {
        if (findObj(img, "libplugA") && findObj(img, "libplugB"))
            break;
        bpatch.pollForStatusChange();
        usleep(50000);
    }
    proc->stopExecution();

    BPatch_object *A{findObj(img, "libplugA")};
    BPatch_object *B{findObj(img, "libplugB")};
    t.check(A != nullptr, "libplugA seen after dlopen");
    t.check(B != nullptr, "libplugB seen after dlopen");
    if (A == nullptr || B == nullptr)  {
        stopAndReap(pid);
        return;
    }

    size_t nA{funcCount(A)};
    t.check(exclude ? (nA == 0) : (nA > 0),
            exclude ? "dlopen'd + matches pattern -> no CFG"
                    : "dlopen'd + no pattern      -> parsed");
    t.check(funcCount(B) > 0, "dlopen'd + does not match pattern -> parsed");

    t.check(findOne(img, "plugA_one") != nullptr, "plugA_one found by name");
    t.check(findOne(img, "plugB_one") != nullptr, "plugB_one found by name");
    callAndCheck(t, proc, img, "plugA_one", 0xAAAA, "call plugA_one()");
    callAndCheck(t, proc, img, "plugB_one", 0xBBBB, "call plugB_one()");

    recordAnalysisTotals(img);

    proc->detach(continueRunning);
    stopAndReap(pid);
}


static void sceneRewrite(Tally &t, BPatch &bpatch, bool exclude, bool intoDep)
{
    BPatch_binaryEdit *be{bpatch.openBinary("./mutatee", withDependencies)};
    t.check(be != nullptr, "openBinary of the executable");
    if (be == nullptr)
        return;
    BPatch_image *img{be->getImage()};

    std::vector<BPatch_object *> objs;
    img->getObjects(objs);
    BPatch_object *lib{findObj(img, "libtoc")};
    t.check(lib != nullptr, "dependency opened");
    t.check(objs.size() > 2, "dependency discovery continued past it");
    if (lib == nullptr)
        return;

    size_t n{funcCount(lib)};
    t.check(exclude ? (n == 0) : (n > 0),
            exclude ? "excluded dependency has no CFG up front"
                    : "dependency parsed up front");

    // First through the dependency's own BPatch_object, before anything else
    // asks for toc_get.  An object searches only the modules it was made
    // with, so an excluded object must have them from the start.
    std::vector<BPatch_function *> viaObj;
    if (intoDep)  {
        lib->findFunction("toc_get", viaObj);
        t.check(viaObj.size() == 1,
                "toc_get found through the dependency's object");
    }

    BPatch_function *target{intoDep ? findOne(img, "toc_get")
                                    : findOne(img, "main")};
    t.check(target != nullptr,
            intoDep ? "toc_get found (inside the dependency)"
                    : "main found (in the executable)");
    if (target == nullptr)
        return;
    if (intoDep)  {
        t.check(viaObj.size() == 1 && viaObj[0] == target,
                "the object and the image find the same toc_get");
    }

    std::vector<BPatch_point *> *pts{target->findPoint(BPatch_entry)};
    t.check(pts && !pts->empty(), "entry point found");
    if (!pts || pts->empty())
        return;

    BPatch_function *pf{findOne(img, "printf")};
    t.check(pf != nullptr, "printf found for the snippet");
    if (pf == nullptr)
        return;

    std::vector<BPatch_snippet *> args;
    const char *text{intoDep ? "instrumented: dependency\n"
                             : "instrumented: executable\n"};
    args.push_back(new BPatch_constExpr(text));
    t.check(be->insertSnippet(BPatch_funcCallExpr(*pf, args), *pts) != nullptr,
            intoDep ? "snippet inserted into the dependency"
                    : "snippet inserted into the executable");

    // Counted before writing: writeFile gives every symbol an index, so
    // afterwards an index no longer says the function came from the binary.
    recordAnalysisTotals(img);

    t.check(be->writeFile("out/mutatee"),
            "writeFile produced the rewritten binary");
}


// Dyninst keeps each image it parses and reuses it for a later open of the
// same file.  An image records whether it was excluded, so a later open that
// decides differently must get its own image.  Here one libtoc.so is opened
// three times, and the three opens decide differently.
static void sceneReopen(Tally &t, BPatch &bpatch, bool exclude)
{
    BPatch_binaryEdit *be{bpatch.openBinary("./mutatee", withDependencies)};
    t.check(be != nullptr, "openBinary of the executable");
    if (be == nullptr)
        return;

    BPatch_object *dep{findObj(be->getImage(), "libtoc")};
    t.check(dep != nullptr, "dependency opened");
    if (dep == nullptr)
        return;

    size_t asDependency{funcCount(dep)};
    t.check(exclude ? (asDependency == 0) : (asDependency > 0),
            exclude ? "excluded as a dependency" : "parsed as a dependency");

    // The same path Dyninst resolved, so that the open reaches the kept
    // image; another spelling of the path would not.
    std::string path{dep->pathName()};
    t.check(!path.empty(), "dependency path recorded");
    if (path.empty())
        return;

    // A file named to openBinary is always analyzed.
    BPatch_binaryEdit *lib{bpatch.openBinary(path.c_str())};
    t.check(lib != nullptr, "openBinary of the library itself");
    if (lib == nullptr)
        return;

    BPatch_object *own{findObj(lib->getImage(), "libtoc")};
    t.check(own != nullptr, "library opened as its own target");
    t.check(own && funcCount(own) > 0, "a library named outright is analyzed");

    // Clearing the patterns must reach the next open of a file opened under
    // them.  This comes before any lookup by name: a function parsed on
    // demand would add to the excluded image's count.
    bpatch.clearAnalysisExcludePatterns();
    BPatch_binaryEdit *after{bpatch.openBinary("./mutatee", withDependencies)};
    t.check(after != nullptr, "openBinary of the executable a second time");
    if (after == nullptr)
        return;

    BPatch_object *now{findObj(after->getImage(), "libtoc")};
    t.check(now != nullptr, "dependency opened a second time");
    t.check(now && funcCount(now) > 0,
            "dependency analyzed once the patterns are cleared");

    // The library opened outright has a CFG, not just a function count.
    BPatch_function *f{findOne(lib->getImage(), "toc_get")};
    t.check(f != nullptr, "toc_get found in the library opened outright");
    std::vector<BPatch_point *> *pts{f ? f->findPoint(BPatch_entry) : nullptr};
    t.check(pts && !pts->empty(), "its entry point can be instrumented");

    // The later opens built their own images and left the first one alone.
    t.checkVal(static_cast<long>(funcCount(dep)),
               static_cast<long>(asDependency),
               "the first edit still sees what it was given");

    // A lookup in the first edit's dependency, now that an analyzed image of
    // the same file exists.  The two images share the file's Symtab, but each
    // must answer from its own CFG: in the excluded one, toc_sum is parsed on
    // demand.  Nothing has looked up toc_sum before.
    BPatch_function *depSum{findOneIn(be->getImage(), dep, "toc_sum")};
    t.check(depSum != nullptr, "toc_sum found in the first edit's dependency");
    pts = depSum ? depSum->findPoint(BPatch_entry) : nullptr;
    t.check(pts && !pts->empty(), "its entry point can be instrumented");

    // That parse didn't take the function from the analyzed image.
    BPatch_function *ownSum{findOneIn(lib->getImage(), own, "toc_sum")};
    t.check(ownSum != nullptr, "toc_sum found in the library opened outright");
    pts = ownSum ? ownSum->findPoint(BPatch_entry) : nullptr;
    t.check(pts && !pts->empty(), "its entry point can be instrumented");
}


// A call in a function parsed on demand must name its callee.  On ppc64
// (ELFv2) a function that uses the TOC has two entry points: a global one
// that sets r2, and a local one 8 bytes later that skips it.  The symbol is
// on the global entry, but a call within the object goes to the local one,
// so the parse finds a function there with no symbol.  Dyninst must pair the
// two entries for the callee to get its name.  Elsewhere there is one entry.
static void sceneCallee(Tally &t, BPatch &bpatch, bool exclude)
{
    BPatch_binaryEdit *be{bpatch.openBinary("./mutatee", withDependencies)};
    t.check(be != nullptr, "openBinary of the executable");
    if (be == nullptr)
        return;
    BPatch_image *img{be->getImage()};

    BPatch_object *dep{findObj(img, "libtoc")};
    t.check(dep != nullptr, "dependency opened");
    if (dep == nullptr)
        return;

    size_t n{funcCount(dep)};
    t.check(exclude ? (n == 0) : (n > 0),
            exclude ? "excluded dependency has no CFG up front"
                    : "dependency parsed up front");

    // Only the caller is looked up by name.  A lookup of the callee would
    // pair its entry points another way, and the check below would pass even
    // if the parse hadn't paired them.
    BPatch_function *caller{findOne(img, "toc_chain")};
    t.check(caller != nullptr,
            exclude ? "toc_chain parsed on demand" : "toc_chain found");
    if (caller == nullptr)
        return;

    std::vector<BPatch_point *> *calls{caller->findPoint(BPatch_subroutine)};
    t.check(calls != nullptr && !calls->empty(), "toc_chain has a call site");
    if (calls == nullptr || calls->empty())
        return;

    std::string seen;
    bool named{false};
    for (auto *call : *calls)  {
        BPatch_function *callee{call->getCalledFunction()};
        std::string name{callee ? callee->getName() : "<none>"};
        if (!seen.empty())
            seen += ", ";
        seen += name;
        if (name == "toc_leaf")
            named = true;
    }

    t.check(named, "the call names toc_leaf, not a function invented for it");
    if (!named)  {
        // targ<hex> is the parser's name for code with no symbol.  On ppc64
        // its address should be 8 past toc_leaf.
        std::printf("      callees seen: %s\n", seen.c_str());
        for (auto *call : *calls)  {
            std::printf("      getCalledFunctionName: %s\n",
                        call->getCalledFunctionName().c_str());
        }

        // Look toc_leaf up by name, then ask again.  A name that appears only
        // now means the parse paired the entries but the BPatch layer wasn't
        // told: mapped_object::linkPowerPreamble runs only on what a lookup
        // by name returns.
        findOne(img, "toc_leaf");
        std::vector<BPatch_point *> *again{
            caller->findPoint(BPatch_subroutine)};
        BPatch_function *now{(again && !again->empty())
                                 ? (*again)[0]->getCalledFunction()
                                 : nullptr};
        std::printf("      after looking toc_leaf up by name: %s\n",
                    now ? now->getName().c_str() : "<none>");
    }

    // The callee must be a function that can be instrumented, not just a
    // name.
    BPatch_function *leaf{(*calls)[0]->getCalledFunction()};
    std::vector<BPatch_point *> *entry{
        leaf ? leaf->findPoint(BPatch_entry) : nullptr};
    t.check(entry != nullptr && !entry->empty(),
            "the callee has an entry point");
}


// The worker: one scenario, one run, in a directory already prepared.  It
// leaves its check counts in tally.txt for the parent.
static ExitCode runWorker(const ScenarioInfo &s, bool exclude)
{
    BPatch bpatch;
    if (exclude)  {
        bpatch.addAnalysisExcludePattern("libtoc.so*");
        bpatch.addAnalysisExcludePattern("libplugA.so*");
        // Must be ignored: the runtime library is never excluded.
        bpatch.addAnalysisExcludePattern("libdyninstAPI_RT*");
    }

    Tally t;
    switch (s.scenario)  {
    case Scenario::Create:
        sceneCreate(t, bpatch, exclude);
        break;
    case Scenario::Attach:
        sceneAttach(t, bpatch, exclude);
        break;
    case Scenario::Dlopen:
        sceneDlopen(t, bpatch, exclude);
        break;
    case Scenario::Rewrite:
        sceneRewrite(t, bpatch, exclude, false);
        break;
    case Scenario::RewriteDep:
        sceneRewrite(t, bpatch, exclude, true);
        break;
    case Scenario::Reopen:
        sceneReopen(t, bpatch, exclude);
        break;
    case Scenario::Callee:
        sceneCallee(t, bpatch, exclude);
        break;
    }

    std::ofstream out("tally.txt");
    out << t.checks << " " << t.failures << "\n";
    return t.failures == 0 ? Pass : Fail;
}


// ------------------------------------------------------------- orchestration


// The worker is this program run again from another directory, so it needs
// an absolute path.
static std::string selfPath(const char *argv0)
{
    char buf[4096];
    ssize_t n{readlink("/proc/self/exe", buf, sizeof(buf) - 1)};
    if (n > 0)  {
        buf[n] = '\0';
        return buf;
    }
    char *r{realpath(argv0, nullptr)};
    if (r != nullptr)  {
        std::string s{r};
        free(r);
        return s;
    }
    return argv0;
}


// processCreate preloads the runtime library through the library search path,
// not through DYNINSTAPI_RT_LIB, so its directory must be on LD_LIBRARY_PATH.
static void putRuntimeOnLibraryPath()
{
    std::string dir{runtimeDir()};
    if (dir.empty())
        return;

    const char *old{getenv("LD_LIBRARY_PATH")};
    if (old != nullptr && *old != '\0')  {
        std::string cur{old};
        if (cur == dir || cur.compare(0, dir.size() + 1, dir + ":") == 0)
            return;
        dir += ":" + cur;
    }
    setenv("LD_LIBRARY_PATH", dir.c_str(), 1);
}


static bool copyFile(const std::string &from, const std::string &to)
{
    std::ifstream in(from, std::ios::binary);
    if (!in)
        return false;
    std::ofstream out(to, std::ios::binary | std::ios::trunc);
    if (!out)
        return false;
    out << in.rdbuf();
    out.close();
    struct stat st;
    if (stat(from.c_str(), &st) == 0)
        chmod(to.c_str(), st.st_mode);
    return true;
}


// A fresh directory for each run, since rewriting changes the libraries.
static bool prepareDir(const std::string &dir)
{
    std::string rm{"rm -rf '" + dir + "'"};
    if (std::system(rm.c_str()) != 0)
        return false;
    if (mkdir(dir.c_str(), 0755) != 0)
        return false;
    if (mkdir((dir + "/out").c_str(), 0755) != 0)
        return false;

    for (const char *name : { "libtoc.so", "libplugA.so", "libplugB.so",
                              "mutatee" })  {
        if (!copyFile(std::string(ARTIFACT_DIR) + "/" + name,
                      dir + "/" + name))
            return false;
    }
    return true;
}


// Runs one scenario and mode as a child process in its own directory, so that
// one run's Dyninst state can't reach the next.  Returns its exit status.
static int runChild(const std::string &self, const ScenarioInfo &s,
                    bool exclude, const std::string &dir)
{
    std::fflush(stdout);
    pid_t pid{fork()};
    if (pid == 0)  {
        if (chdir(dir.c_str()) != 0)
            _exit(SetupError);
        execl(self.c_str(), self.c_str(), "--worker", s.name,
              exclude ? "exclude" : "baseline", static_cast<char *>(nullptr));
        _exit(127);
    }
    int status{0};
    waitpid(pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : Fail;
}


static bool readTally(const std::string &dir, Tally &t)
{
    std::ifstream in(dir + "/tally.txt");
    in >> t.checks >> t.failures;
    return static_cast<bool>(in);
}


// Runs the rewritten binary, and returns what it printed.
static std::string runRewritten(const std::string &dir)
{
    std::string exe{dir + "/out/mutatee"};
    struct stat st;
    if (stat(exe.c_str(), &st) != 0)
        return "";

    std::fflush(stdout);
    pid_t pid{fork()};
    if (pid == 0)  {
        if (chdir(dir.c_str()) != 0)
            _exit(SetupError);
        int fd{open("ran.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644)};
        if (fd >= 0)  {
            dup2(fd, 1);
            dup2(fd, 2);
            close(fd);
        }
        // "." first, so the rewritten library beside it is the one loaded.
        std::string ld{"."};
        std::string rt{runtimeDir()};
        if (!rt.empty())
            ld += ":" + rt;
        const char *oldLd{getenv("LD_LIBRARY_PATH")};
        if (oldLd != nullptr && *oldLd != '\0')
            ld += std::string(":") + oldLd;
        setenv("LD_LIBRARY_PATH", ld.c_str(), 1);
        execl("./out/mutatee", "./out/mutatee", static_cast<char *>(nullptr));
        _exit(127);
    }
    int status{0};
    waitpid(pid, &status, 0);

    std::ifstream in(dir + "/ran.txt");
    std::string all;
    std::string line;
    while (std::getline(in, line))  {
        // The mutatee indents its lines for this log; drop that, since the
        // text is printed on one line.
        size_t text{line.find_first_not_of(' ')};
        if (text != std::string::npos)
            line.erase(0, text);
        all += line + "\n";
    }
    return all;
}


// Object and entry address name a function across two runs.  Its name
// doesn't: a function with several symbols at one address can report a
// different one each run.
struct PresentEntry
{
    std::string cls;
    std::string name;
};


static std::map<std::string, PresentEntry> readPresent(const std::string &dir)
{
    std::map<std::string, PresentEntry> byAddr;
    std::ifstream in(dir + "/present.txt");
    std::string line;
    while (std::getline(in, line))  {
        size_t a{line.find('\t')};
        size_t b{a == std::string::npos ? a : line.find('\t', a + 1)};
        size_t c{b == std::string::npos ? b : line.find('\t', b + 1)};
        if (c == std::string::npos)
            continue;
        PresentEntry e;
        e.cls = line.substr(b + 1, c - b - 1);
        e.name = line.substr(c + 1);
        byAddr[line.substr(0, b)] = e;     // object and address
    }
    return byAddr;
}


// Lists the functions that differ between the runs.  A function that only
// reports another of its names is counted, not listed: there are thousands.
static void reportNameDiff(const std::string &baseDir,
                           const std::string &exclDir)
{
    std::map<std::string, PresentEntry> base{readPresent(baseDir)};
    std::map<std::string, PresentEntry> excl{readPresent(exclDir)};
    if (base.empty() && excl.empty())
        return;

    const size_t maxShown{8};
    size_t renamed{0};
    size_t shown{0};
    size_t missing{0};
    size_t added{0};

    for (auto const &b : base)  {
        auto found = excl.find(b.first);
        if (found == excl.end())  {
            missing++;
            if (shown++ < maxShown)  {
                std::printf("        only in baseline: %s  %s  %s\n",
                            b.first.c_str(), b.second.cls.c_str(),
                            b.second.name.c_str());
            }
        }  else if (found->second.cls != b.second.cls)  {
            std::printf("        class changed: %s  %s -> %s  (%s)\n",
                        b.first.c_str(), b.second.cls.c_str(),
                        found->second.cls.c_str(), b.second.name.c_str());
        }  else if (found->second.name != b.second.name)  {
            renamed++;
        }
    }
    shown = 0;
    for (auto const &e : excl)  {
        if (base.find(e.first) == base.end())  {
            added++;
            if (shown++ < maxShown)  {
                std::printf("        only in excluded: %s  %s  %s\n",
                            e.first.c_str(), e.second.cls.c_str(),
                            e.second.name.c_str());
            }
        }
    }
    std::printf("        (%zu absent when excluded, %zu new, %zu same address "
                "under another name)\n", missing, added, renamed);
}


static size_t difference(size_t a, size_t b)
{
    return a > b ? a - b : b - a;
}


// Compares the baseline and excluded counts.
static void compareTotals(Tally &t, const AnalysisTotals &base,
                          const AnalysisTotals &excl, const std::string &name)
{
    // The symbol tables are the same files either way, so they must name
    // the same functions.
    bool sameSymtab{base.present.fromSymtab == excl.present.fromSymtab};
    t.checkCount(sameSymtab, "same symtab functions present",
                 base.present.fromSymtab, excl.present.fromSymtab);
    if (!sameSymtab)
        reportNameDiff(name + ".baseline", name + ".excluded");

    // The number of functions parsing adds to the symbol table differs
    // between runs even without exclusion: the parallel parse finds a few
    // more or fewer.  Only a large change is a failure.
    t.checkCount(difference(base.present.discovered, excl.present.discovered)
                     <= maxDiscoveredDrift,
                 "discovered functions present within threshold",
                 base.present.discovered, excl.present.discovered);

    // Only ParseAPI's CFGModifier adds these, and nothing here uses it.  If
    // any appear, the counts include functions this test doesn't expect.
    t.checkCount(base.analyzed.userAdded == 0 && excl.analyzed.userAdded == 0
                     && base.present.userAdded == 0
                     && excl.present.userAdded == 0,
                 "no user-added functions",
                 base.analyzed.userAdded, excl.analyzed.userAdded);

    // What exclusion is for: less analysis, counted over every object.
    t.checkCount(base.analyzed.total >= excl.analyzed.total + minFunctionsSaved,
                 "far fewer functions when excluded",
                 base.analyzed.total, excl.analyzed.total);
    t.checkCount(base.blocksAnalyzed >= excl.blocksAnalyzed + minBlocksSaved,
                 "far fewer blocks when excluded",
                 base.blocksAnalyzed, excl.blocksAnalyzed);
}


// One scenario: a baseline run and an excluded run, then a comparison of the
// two.  The checks go in `t`.
static ExitCode runScenario(Tally &t, const std::string &self,
                            const ScenarioInfo &s, bool byHand)
{
    double started{nowSeconds()};
    std::string name{s.name};
    std::printf("=== %s ===\n", s.name);
    if (s.live && !DYNINST_ENABLE_DYNAMIC_TESTS)  {
        skip_message("needs a live process (DYNINST_ENABLE_DYNAMIC_TESTS=OFF)");
        std::printf("=== %s: skipped ===\n\n", s.name);
        return Skipped;
    }
    int failuresBefore{t.failures};

    // A rewriting scenario must show its snippet ran.  Comparing the two
    // runs isn't enough: if the rewritten binary loaded the original library,
    // both runs would agree.
    bool rewriting{s.scenario == Scenario::Rewrite
                   || s.scenario == Scenario::RewriteDep};
    std::string marker{s.scenario == Scenario::RewriteDep
                           ? "instrumented: dependency"
                           : "instrumented: executable"};

    std::string output[2];
    AnalysisTotals totals[2];
    bool haveTotals[2]{false, false};
    double seconds[2]{0.0, 0.0};

    for (int mode = 0; mode < 2; mode++)  {
        double modeStarted{nowSeconds()};
        bool exclude{mode == 1};
        std::string dir{name + (exclude ? ".excluded" : ".baseline")};
        std::printf("  -- %s --\n", exclude ? "excluded" : "baseline");

        if (!prepareDir(dir))  {
            std::fprintf(stderr, "could not prepare '%s'\n", dir.c_str());
            return SetupError;
        }

        int status{runChild(self, s, exclude, dir)};
        Tally worker;
        if (readTally(dir, worker))
            t.add(worker);
        if (status != Pass && worker.failures == 0)  {
            t.check(false, "worker exited with status "
                               + std::to_string(status));
        }

        output[mode] = runRewritten(dir);
        if (!output[mode].empty())  {
            std::string one{output[mode]};
            std::replace(one.begin(), one.end(), '\n', '|');
            std::printf("    rewritten binary output: %s\n", one.c_str());
        }
        if (rewriting)  {
            t.check(output[mode].find(marker) != std::string::npos,
                    "instrumentation actually ran");
        }

        haveTotals[mode] = readAnalysisTotals(dir, totals[mode]);
        seconds[mode] = nowSeconds() - modeStarted;
        if (byHand && haveTotals[mode])  {
            bool vsBaseline{exclude && haveTotals[0]};
            reportTotals(totals[mode], vsBaseline ? &totals[0] : nullptr);
        }
        if (byHand && exclude)  {
            std::printf("    %-52s %9.3f (delta: %+.3f)\n", "duration (sec)",
                        seconds[1], seconds[1] - seconds[0]);
        }  else if (byHand)  {
            std::printf("    %-52s %9.3f\n", "duration (sec)", seconds[0]);
        }
    }

    // A rewritten binary must behave the same either way.
    if (rewriting)  {
        t.check(output[0] == output[1],
                "rewritten output identical baseline vs excluded");
    }
    if (haveTotals[0] && haveTotals[1])
        compareTotals(t, totals[0], totals[1], name);

    bool passed{t.failures == failuresBefore};
    if (byHand)  {
        std::printf("=== %s: %s (%.3f sec) ===\n\n", s.name,
                    passed ? "passed" : "FAILED", nowSeconds() - started);
    }  else  {
        std::printf("=== %s: %s ===\n\n", s.name, passed ? "passed" : "FAILED");
    }
    return passed ? Pass : Fail;
}


// Dyninst finds its runtime library through DYNINSTAPI_RT_LIB.  Without it
// every scenario fails deep inside Dyninst, so check it once here.
static bool runtimeLibraryUsable()
{
    const char *rt{getenv("DYNINSTAPI_RT_LIB")};
    if (rt == nullptr || *rt == '\0')  {
        std::fprintf(stderr,
                     "error: DYNINSTAPI_RT_LIB is not set; set it to the "
                     "full path of\n"
                     "       libdyninstAPI_RT.so\n");
        return false;
    }
    if (access(rt, R_OK) != 0)  {
        std::fprintf(stderr, "error: can't read DYNINSTAPI_RT_LIB (%s)\n", rt);
        return false;
    }
    return true;
}


int main(int argc, char **argv)
{
    if (!runtimeLibraryUsable())
        return SetupError;
    putRuntimeOnLibraryPath();

    // Used by runChild: one scenario and one mode in this directory.
    if (argc == 4 && std::string(argv[1]) == "--worker")  {
        const ScenarioInfo *s{findScenario(argv[2])};
        if (s == nullptr)
            return SetupError;
        return runWorker(*s, std::string(argv[3]) == "exclude");
    }

    std::vector<const ScenarioInfo *> chosen;
    if (argc == 1)  {
        for (auto const &s : scenarios)
            chosen.push_back(&s);
    }  else if (argc == 2 && findScenario(argv[1]) != nullptr)  {
        chosen.push_back(findScenario(argv[1]));
    }  else  {
        std::string names;
        for (auto const &s : scenarios)
            names += std::string(names.empty() ? "" : "|") + s.name;
        std::fprintf(stderr, "usage: %s [%s]\n", argv[0], names.c_str());
        return SetupError;
    }

    // ctest reports its own timing, so durations and counts are printed only
    // for a run by hand.
    bool byHand{getenv("CTEST_INTERACTIVE_DEBUG_MODE") == nullptr};
    std::string self{selfPath(argv[0])};
    double started{nowSeconds()};

    Tally t;
    bool setupOk{true};
    size_t skipped{0};
    for (auto *s : chosen)  {
        ExitCode rc{runScenario(t, self, *s, byHand)};
        if (rc == SetupError)
            setupOk = false;
        else if (rc == Skipped)
            skipped++;
    }

    if (skipped == chosen.size())
        return Skipped;

    const char *result{!setupOk ? "SETUP ERROR"
                       : t.failures != 0 ? "FAILURES" : "ALL PASS"};
    std::printf("%s: %d of %d checks failed", result, t.failures, t.checks);
    if (skipped != 0)
        std::printf(", %zu scenarios skipped", skipped);
    if (byHand)
        std::printf(" (%.3f sec)", nowSeconds() - started);
    std::printf("\n");

    if (!setupOk)
        return SetupError;
    return t.failures == 0 ? Pass : Fail;
}
