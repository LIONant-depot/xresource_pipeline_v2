#ifndef ASSERT_MGR_HPP
#define ASSERT_MGR_HPP
#pragma once

#ifndef NOMINMAX
    #define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#ifdef ERROR
    #undef ERROR
#endif

#include <algorithm>
#include <filesystem>
#include <cstdlib>
#include <chrono>
#include <queue>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <condition_variable>
#include <thread>
#include <deque>
#include <cwctype>
#include <iostream>
#include <fstream>


#include "dependencies/xproperty/source/xcore/my_properties.h"
#include "dependencies/xcontainer/source/xcontainer.h"
#include "dependencies/xdelegate/source/xdelegate.h"
#include "dependencies/xscheduler/source/xscheduler.h"
#include "dependencies/xstrtool/source/xstrtool.h"
#include "dependencies/xresource_guid/source/xresource_guid.h"

#define XRESOURCE_PIPELINE_NO_COMPILER
#include "dependencies/xresource_pipeline_v2/source/xresource_pipeline.h"

#include "xresource_editor_plugin_mgr.h"
#include "xresource_editor_plugin_icon_atlas.h"
#include "xresource_editor_virtual_chain.h"
#include "xresource_editor_compile_orders.h"
#include "xresource_editor_compile_schedule.h"

namespace xresource_editor
{
    // The time of a file that is not there (or of an input that must count as older than everything): earlier than any real file.
    // Not file_time_type{}: that is the epoch of the file clock, 1601 for MSVC's but 2174 for libstdc++'s, where it would be NEWER than
    // every file - a resource that was never compiled would look up to date and nothing would ever compile (Linux port).
    inline std::filesystem::file_time_type NoFileTime() noexcept
    {
#if defined(_WIN32)
        return {};
#else
        return std::chrono::file_clock::from_sys(std::chrono::sys_seconds{});      // 1970
#endif
    }
}

namespace xresource_editor
{
    namespace details
    {

        // Primary template
        template<typename T>
        struct function_traits;

        // Specialization for function pointers
        template<typename R, typename... Args>
        struct function_traits<R(*)(Args...)>
    {
            using result_type = R;
            static constexpr std::size_t arity = sizeof...(Args);

            template<std::size_t N>
            struct arg
            {
                static_assert(N < arity, "Argument index out of range");
                using type = typename std::tuple_element<N, std::tuple<Args...>>::type;
            };
        };

        // Specialization for member function pointers (e.g., lambdas)
        template<typename C, typename R, typename... Args>
        struct function_traits<R(C::*)(Args...) const> {
            using result_type = R;
            static constexpr std::size_t arity = sizeof...(Args);

            template<std::size_t N>
            struct arg
            {
                static_assert(N < arity, "Argument index out of range");
                using type = typename std::tuple_element<N, std::tuple<Args...>>::type;
            };
        };

        // Helper to deduce from callable objects (like lambdas)
        template<typename T>
        struct function_traits : function_traits<decltype(&T::operator())> {};
    }

    //------------------------------------------------------------------------------------------------
    // Asset dependency paths (dependencies.txt, relative to the library). The KEY of an asset (m_AssetDataBase, the file monitor) is the path lowercased with
    // backslashes: one key whatever case or slashes a compiler, a descriptor or the OS uses for the file. The PATH of an asset (asset::m_Path) is the file as it is
    // on disk, with '/', because a case-sensitive filesystem (Linux) only finds a file by its own name: "assets\meadow.exr" is not "Assets/meadow.exr" there.
    inline std::wstring AssetPathKey(std::wstring Path) noexcept
    {
        std::ranges::transform(Path, Path.begin(), [](wchar_t c) noexcept { return static_cast<wchar_t>(std::towlower(c)); });
        std::ranges::replace(Path, L'/', L'\\');
        return Path;
    }

    // The path of the file on disk for a dependency path, relative to the library, with '/'. The path as written when that file exists; else each part is looked
    // up in its folder ignoring case: the fallback for dependencies.txt files written before the compilers kept the case (they hold the path lowercased with '\').
    // A file that is not there at all comes back as given: the caller still sees it missing (and compiles the resource again, as it must).
    inline std::wstring ResolveAssetPath(std::wstring_view LibraryPath, std::wstring RelPath) noexcept
    {
        std::ranges::replace(RelPath, L'\\', L'/');
        std::error_code Ec;
        if (std::filesystem::exists(std::filesystem::path(LibraryPath) / RelPath, Ec)) return RelPath;
        if (std::filesystem::path(RelPath).is_absolute()) return RelPath;          // not a path in the library: nothing to look up

        std::filesystem::path Folder = LibraryPath;
        std::wstring          Resolved;
        for (std::size_t Start = 0; Start <= RelPath.size(); )
        {
            const auto End  = std::min(RelPath.find(L'/', Start), RelPath.size());
            std::wstring Part = RelPath.substr(Start, End - Start);
            Start = End + 1;
            if (Part.empty()) continue;
            if (false == std::filesystem::exists(Folder / Part, Ec))
            {
                const auto Key = AssetPathKey(Part);
                bool       bFound = false;
                for (std::filesystem::directory_iterator It(Folder, Ec), Last; !Ec && It != Last; It.increment(Ec))
                {
                    if (auto Name = It->path().filename().wstring(); AssetPathKey(Name) == Key) { Part = std::move(Name); bFound = true; break; }
                }
                if (false == bFound) return RelPath;
            }
            Folder /= Part;
            Resolved += (Resolved.empty() ? L"" : L"/") + Part;
        }
        return Resolved;
    }

    //------------------------------------------------------------------------------------------------

    inline std::chrono::zoned_time<std::chrono::milliseconds> ConvertToStdTime(std::filesystem::file_time_type FileTime)
{
        // Convert file_time_type to system_clock time_point
        auto sctp = std::chrono::time_point_cast<std::chrono::system_clock::duration>
        (
            FileTime - std::filesystem::file_time_type::clock::now() + std::chrono::system_clock::now()
        );

        // Cast to milliseconds
        auto sctp_milliseconds = std::chrono::time_point_cast<std::chrono::milliseconds>(sctp);

        // Create zoned_time with the current time zone
        return std::chrono::zoned_time{ std::chrono::current_zone(), sctp_milliseconds };
    }

    //------------------------------------------------------------------------------------------------
    inline
    std::string move_directory(std::wstring_view destination_path, std::wstring_view source_path, bool bOverride = true ) noexcept
    {
        try
        {
            if (bOverride)
            {
                if (std::filesystem::exists(destination_path))
                {
                    std::filesystem::remove_all(destination_path); // Remove existing destination
                }
            }

            // Move the directory from source_path to destination_path
            std::filesystem::rename(source_path, destination_path);
        }
        catch (const std::filesystem::filesystem_error& e)
        {
            return std::format("Error moving directory: {}", e.what() );
        }
        catch (const std::exception& e)
        {
            return std::format ("Unexpected error: {}", e.what() );
        }
        return {};
    }

    //------------------------------------------------------------------------------------------------
    inline
    std::string create_directory_path(std::wstring_view full_path) noexcept
    {
        try
        {
            std::wstring current_path;

            // Handle paths starting with a separator (e.g., L"/root" or L"C:\\root")
            if (!full_path.empty() && (full_path[0] == L'/' || full_path[0] == L'\\'))
            {
                current_path = std::wstring(1, full_path[0]); // Start with root separator
            }

            // Iterate through the path segments
            size_t start = (current_path.empty() ? 0 : 1); // Skip initial separator if already added
            while (start < full_path.size())
            {
                // Find the next separator
                size_t end = full_path.find_first_of(L"/\\", start);
                if (end == std::wstring_view::npos)
                    end = full_path.size(); // No more separators, use the rest of the string

                // Append the current segment to the path
                current_path += full_path.substr(start, end - start);

                // Create the directory if it doesn't exist
                if (!std::filesystem::exists(current_path))
                {
                    std::filesystem::create_directory(current_path);
                }

                // Move to the next segment (skip the separator)
                start = end + 1;

                // Add separator for the next iteration if not at the end
                if (start < full_path.size())
                    current_path += full_path[end];
            }
        }
        catch (const std::filesystem::filesystem_error& e)
        {
            return std::format( "Error creating directory path: {}", e.what() );
        }
        catch (const std::exception& e)
        {
            return std::format( "Unexpected error: ", e.what() );
        }

        return {};
    }

    //------------------------------------------------------------------------------------------------
    inline
    std::variant<bool, std::string> has_content(std::wstring_view folder_path) noexcept
    {
        try
        {
            // Convert std::wstring_view to std::filesystem::path
            std::filesystem::path path(folder_path);

            // Check if the path exists and is a directory
            if (!std::filesystem::exists(path))
                return std::format("Error There is not such directory path: {}", xstrtool::To(folder_path) );
            
            if (!std::filesystem::is_directory(path))
                return std::format("Error This given path is not a directory: {}", xstrtool::To(folder_path));

            // Check if the directory has any entries
            auto dir_iter = std::filesystem::directory_iterator(path);
            return dir_iter != std::filesystem::directory_iterator(); // True if not empty
        }
        catch (const std::filesystem::filesystem_error& e)
        {
            return std::format("Error creating directory path: {}", e.what());
        }
        catch (const std::exception& e)
        {
            return std::format("Unexpected error: ", e.what());
        }
    }


    //------------------------------------------------------------------------------------------------
    // Function to extract the directory path (excluding filename) from a std::wstring_view
    inline
    std::wstring get_directory_path(std::wstring_view full_path) noexcept
    {
        // Convert std::wstring_view to std::filesystem::path
        std::filesystem::path path(full_path);

        // Get the parent directory path (excludes filename)
        return path.parent_path().wstring();
    }

    //------------------------------------------------------------------------------------------------
    // Function to extract the filename from a std::wstring_view
    inline
    std::wstring get_filename(std::wstring_view full_path)
    {
        // Convert std::wstring_view to std::filesystem::path
        std::filesystem::path path(full_path);

        // Get the filename (last component of the path)
        return path.filename().wstring();
    }

    //------------------------------------------------------------------------------------------------
    // Function to remove a substring from a std::wstring
    inline
    std::wstring remove_substring(std::wstring_view str, std::wstring_view to_remove)
    {
        if (to_remove.empty()) return std::wstring(str); // Nothing to remove, return as-is

        std::wstring result(str); // Convert str to modifiable wstring
        size_t pos = 0;

        while ((pos = result.find(to_remove, pos)) != std::wstring::npos)
        {
            result.erase(pos, to_remove.length());
            // pos remains the same after erase to check for overlapping matches
        }

        return result;
    }

    //------------------------------------------------------------------------------------------------

    namespace folder
    {
        static constexpr xresource::type_guid type_guid_v  = xresource::type_guid("folder");
        using guid                                         = xresource::def_guid<type_guid_v>;
        static constexpr guid                 trash_guid_v = {1};
    }

    //------------------------------------------------------------------------------------------------

    struct library
    {
        static constexpr auto  type_guid_v  = xresource::type_guid("library");
        using                  guid         = xresource::def_guid<type_guid_v>;

                                        library     ()          = default;
                                        library     (library&&) = default;
                            library&    operator =  (library&&) = default;

        guid                            m_GUID;                     // This is actually a full guid because it can be either a library or a project
        std::wstring                    m_Path;
        std::wstring                    m_UserDescriptorPath;       // every descriptor: the ones of virtual resources too (their Info.txt links the owner as the parent)
        std::wstring                    m_ResourcePath;

        // PROJECT membership list - "which libraries make up this project" (Project's own role,
        // mirroring how a Level owns a m_Scenes membership list). Only the root project's own copy
        // is ever meant to be saved (see m_bRootProject's own comment) - a nested library entry
        // read back FROM this list has its own m_Libraries left empty, it does not recursively
        // nest a second membership list of its own.
        std::vector<library>            m_Libraries;

        // DEPENDENCY graph edges - "which other libraries does THIS library depend on" (Library's
        // own role, mirroring xecs::scene::instance::m_ParentScenes exactly - see the "Multi-library
        // project model" plan section for the full reasoning). Independent of project membership
        // above - a library's own dependencies travel with IT, not with whichever project currently
        // references it. Unlike m_ParentScenes (guid-only - every scene already lives in the SAME
        // project's own scene folder, nothing to locate), a dependency here can be in a completely
        // different depot, so each entry needs to carry enough to LOCATE it, not just identify it -
        // reuses `library` itself as a lightweight reference (only m_GUID/m_Path meaningfully
        // populated; a dependency stub's own m_Libraries/m_ParentLibraries are never read, only used
        // once EnsureLibraryLoaded re-reads that path's own Library.config.txt fresh).
        std::vector<library>            m_ParentLibraries;

        // True only for the ONE library OpenProject establishes as the project's own root (set
        // there, never anywhere else) - gates m_Libraries' own save flag below. Was declared but
        // never actually set by any code before this change, which is why m_Libraries has never
        // been persisted by anything to date.
        bool                            m_bRootProject      = false;

        // Depot-as-CACHE (Phase B, "Multi-library project model" plan section) - direct user
        // requirement: "The link from a library to a depot could also be fragile... treating it more
        // like a cache than a hardcore link... when broken it could try to discover if it depot has
        // change or if it is not longer part of the source control system... the proper warning to
        // the User and AI... should be made." These two fields are the CACHED depot identity as last
        // confirmed - empty m_DepotProviderId means "never cached yet" (bootstraps silently on first
        // real validation, not a mismatch). They are NEVER written by anything except
        // ValidateDepotLink's own bootstrap/re-confirm path and are NEVER read for anything except
        // comparison against a fresh discovery result - live validation OUTCOME (Confirmed/Mismatch/
        // NoProvider) is runtime-only state on library_db, not persisted here (a stale warning flag
        // baked into a config file would itself become exactly the kind of silently-trusted stale
        // data this whole design is trying to avoid).
        std::string                     m_DepotProviderId;      // e.g. "git" - provider id, not the depot identity itself
        std::string                     m_DepotRepositoryId;    // provider-specific identity (git: remote URL, or canonical root if no remote yet)

        XPROPERTY_DEF
        ( "Library", library
        , obj_member <"GUID", +[](library& L)->std::uint64_t& { return L.m_GUID.m_Instance.m_Value; } >
        , obj_member <"Path", &library::m_Path>
        , obj_member <"ParentLibraries", &library::m_ParentLibraries>
        , obj_member <"DepotProviderId", &library::m_DepotProviderId>
        , obj_member <"DepotRepositoryId", &library::m_DepotRepositoryId>
        , obj_member <"Libraries", &library::m_Libraries
            , member_dynamic_flags<+[]( const library& O )
            {
                xproperty::flags::type Flags{};
                Flags.m_bDontSave = O.m_bRootProject == false;
                return Flags;
            }
            >>
        )
    };
    XPROPERTY_REG(library)

    //------------------------------------------------------------------------------------------------

    namespace project
    {
        static constexpr auto   type_guid_v = xresource::type_guid("project");
        using                   guid        = xresource::def_guid<type_guid_v>;
    }

    //================================================================================================
    struct process_info_job;
    struct library_mgr;

    //================================================================================================
    namespace compilation
    {
        struct entry
        {
            xresource::full_guid    m_FullGuid = {};
            library::guid           m_gLibrary = {};
            int                     m_Priority = {};
            std::uint64_t           m_Order    = 0;     // the compilation order this entry is (see instance::NewOrder): how an editor asks for it to be cancelled
        };
    }

    inline void CompilingThreadWorker(library_mgr& LibMgr, compilation::entry&& Entry);
    namespace compilation { struct instance; }
    inline bool PickReadyEntry(library_mgr& LibMgr, compilation::entry& Out, bool& bQueueEmpty) noexcept;
    inline void RetryFailedAfterUpstream(library_mgr& LibMgr) noexcept;

    namespace compilation
    {
        struct historical_entry
        {
            enum class result : std::uint8_t
            { COMPILING
            , COMPILING_WARNINGS
            , SUCCESS
            , SUCCESS_WARNINGS
            , FAILURE
            , CANCELLED         // the user stopped it (RequestCancel): the compiler and what it started were ended, the resource is not compiled
            , QUEUED            // the order exists and waits for a worker (last in the list: the values above are used as they are)
            };

            struct communication
            {
                std::string     m_Log       = {};
                result          m_Result    = {};
                std::uint64_t   m_Order     = 0;        // the compilation order of this log: library_mgr::CancelCompile takes it
                // when it was queued, when its compiler started and when it ended (zero: not yet): what the Compilation tab shows as times
                std::chrono::steady_clock::time_point m_Queued = {}, m_Begin = {}, m_End = {};
                bool            m_bCancel   = false;    // asked to stop (RequestCancel): RunCommandLine ends the compiler's process tree
            };

            historical_entry()                                      = default;
            historical_entry(historical_entry&&)                    = default;
            historical_entry(const historical_entry&)               = default;
            historical_entry& operator = (historical_entry&&)       = default;
            historical_entry& operator = (const historical_entry&)  = default;

            using log = xcontainer::lock::object<communication, xcontainer::lock::spin>;
            entry                   m_Entry     = {};
            std::shared_ptr<log>    m_Log       = {};
        };

        struct failed_container
        {
            mutable std::mutex                                          m_Mutex;
            std::unordered_map<xresource::full_guid, historical_entry>  m_Map;
        };

        struct compiling_list
        {
            mutable std::mutex                                          m_Mutex;
            std::vector<historical_entry>                               m_List;
        };

        struct historical
        {
            mutable std::mutex                                          m_Mutex;
            std::vector<historical_entry>                               m_List;
        };

        struct settings
        {
            enum class optimization : std::uint8_t
            { O0
            , O1
            , OZ
            };

            enum class debug : std::uint8_t
            { D0
            , D1
            , Dz
            };

            constexpr const wchar_t* getOptimizationLevelString() const noexcept { return m_OptimizationLevel == optimization::O0 ? L"O0" : m_OptimizationLevel == optimization::O1 ? L"O1" : L"Oz";}
            constexpr const wchar_t* getDebugLevelString()        const noexcept { return m_DebugLevel        == debug::D0        ? L"D0" : m_DebugLevel        == debug::D1        ? L"D1" : L"Dz"; }

            std::mutex                                      m_Mutex;
            optimization                                    m_OptimizationLevel     = { optimization::O1 };
            debug                                           m_DebugLevel            = { debug::D0 };
            bool                                            m_bUseDebugCompiler     = { false };
            bool                                            m_bOutputToConsole      = { false };
            int                                             m_MaxHistoricalEntries  = { 200 };
        };

        struct instance
        {
            struct compilation_job : xscheduler::job<0>
            {
                compilation_job(instance& Instance)
                    : xscheduler::job<0>{ xscheduler::universal_string{"COMPILATION_JOB"}, xscheduler::job_definition{ .m_WhenDone = xscheduler::when_done::DO_NOTHING}}
                    , m_Instance{ Instance }
                    {}

                bool ContinueCompiling() const
                {
                    return (m_Instance.m_ManualCompilationTemp.load(std::memory_order_relaxed) ^ m_Instance.m_AutoCompilation.load(std::memory_order_relaxed))
                        && (m_Instance.m_bRunning.load(std::memory_order_relaxed))
                        && !m_Instance.m_PauseCompilation.load(std::memory_order_relaxed);
                }

                // The dispatcher. It stays until nothing is queued AND nothing runs, and looks at the queue all the time, so what is queued while others compile starts
                // at once when there is a worker for it (it used to be seen only when the job ended, after every running compile). An entry waits only for what it
                // really follows: the queued or running resources of the types its type runs after (plugin RunAfter, transitively) - not for every resource of a lower
                // group, as the old level by level wait did.
                void OnRun() noexcept override
                {
                    xscheduler::task_group Compilation({ "COMPILATION" });

                    // I may need to wait a little bit so that lower priority jobs and fill themselves....
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));

                    const int nWorkers = xscheduler::g_System.getWorkerCount();
                    for (;;)
                    {
                        if (not ContinueCompiling()) return;

                        // Let's not saturate the workers that way the editor can do other things... (a compile counts once: m_Dispatched is from the moment it is picked
                        // until it ends, the real number of compiles; m_WorkersWorking only counts the ones a worker has started)
                        if (m_Instance.m_Dispatched.load() < nWorkers)
                        {
                            compilation::entry Entry;
                            bool               bQueueEmpty = false;
                            bool               bPicked     = false;
                            {
                                xcontainer::lock::scope Lk(std::as_const(m_Instance.m_Queue));
                                bPicked = PickReadyEntry(m_Instance.m_LibraryMgr, Entry, bQueueEmpty);
                            }

                            if (bPicked)
                            {
                                const auto Type = Entry.m_FullGuid.m_Type;
                                ++m_Instance.m_Dispatched;
                                m_Instance.TypeStarted(Type);
                                Compilation.Submit([JobEntry = std::move(Entry), Type, this]() mutable
                                    {
                                        CompilingThreadWorker(m_Instance.m_LibraryMgr, std::move(JobEntry));
                                        m_Instance.TypeEnded(Type);
                                        --m_Instance.m_Dispatched;
                                    });
                                continue;                                   // there may be more that can start now
                            }

                            if (bQueueEmpty && m_Instance.m_Dispatched.load() == 0) return;     // nothing queued, nothing running
                        }

                        // Everything queued waits for what runs, or all the workers are busy: look again in a moment (a resource queued now is seen then)
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    }
                }

                void OnReset(void) noexcept override
                {
                    //Let the job reset itself first
                    xscheduler::job<0>::OnReset();

                    // Now we can let the system know we are done
                    m_Instance.m_isCompiling = false;

                    // An entry that was queued while this run was ending found m_isCompiling still set, so it did not start another run, and this run had already
                    // looked at an empty queue: nothing would ever take it, and the resource would stay "waiting" (every later edit of it is ignored while it waits).
                    // The base OnReset above has let go of the system, so the job can be submitted again from here.
                    bool bPending = false;
                    {
                        xcontainer::lock::scope Lk(std::as_const(m_Instance.m_Queue));
                        for (const auto& Level : m_Instance.m_Queue.get()) if (Level.size()) { bPending = true; break; }
                    }
                    if (bPending) m_Instance.StartCompilation();
                    else          RetryFailedAfterUpstream(m_Instance.m_LibraryMgr);
                }

                instance& m_Instance;
            };


            // Plain deque-backed queue, replacing a previous custom lock-free (Michael-Scott) queue.
            // REAL BUG FOUND LIVE (2026-09-11): every single push()/pop() call site already runs
            // under the SAME outer lock (m_Queue below, a real mutex-like xcontainer::lock::object),
            // so the lock-free machinery bought nothing - it only added a subtle correctness hazard
            // for zero benefit: every priority level's queue shared ONE node pool, so a node freed by
            // a pop() on one level could be silently recycled by a push() on another while something
            // elsewhere still held a stale reference across the unlock/relock windows
            // compilation_job's own throttle and wait-for-workers blocks introduce. Live-reproduced:
            // after a large "Recompile All", two resources stayed stuck showing "Waiting to Compile"
            // in the UI forever, even though compilation_job's own Q.pop() (under the identical lock)
            // reported that same level's queue empty and exited normally - a direct contradiction
            // between what pop() saw and what the UI's own begin()/end() walk of the same list saw,
            // both while serialized under the same lock. A plain std::deque, protected by the exact
            // same pre-existing outer lock, is simpler and cannot exhibit this class of bug.
            struct queue
            {
                bool push(entry&& Value) noexcept
                {
                    m_Deque.push_back(std::move(Value));
                    return true;
                }

                bool pop(entry& Value) noexcept
                {
                    if (m_Deque.empty()) return false;
                    Value = std::move(m_Deque.front());
                    m_Deque.pop_front();
                    return true;
                }

                std::size_t size(void) const noexcept { return m_Deque.size(); }

                auto begin()       noexcept { return m_Deque.begin(); }
                auto end()         noexcept { return m_Deque.end(); }
                auto begin() const noexcept { return m_Deque.begin(); }
                auto end()   const noexcept { return m_Deque.end(); }

                std::deque<entry> m_Deque;
            };
            using lock_queue = xcontainer::lock::object<std::vector<queue>, xcontainer::lock::semaphore_reentrant >;

            library_mgr&                                    m_LibraryMgr;
            settings                                        m_Settings              = {};
            std::atomic_bool                                m_bRunning              = { true  };
            std::atomic_bool                                m_AutoCompilation       = { true  };
            std::atomic_bool                                m_ManualCompilationTemp = { false };
            std::atomic_bool                                m_PauseCompilation      = { false };
            std::atomic_bool                                m_isCompiling           = { false };
            std::atomic_int                                 m_WorkersWorking        = { 0 };   // the compiles a worker has started (what the views show)
            std::atomic_int                                 m_Dispatched            = { 0 };   // the compiles picked and not ended: what the dispatcher counts against the workers
            std::mutex                                      m_RunningMutex;
            std::unordered_map<xresource::type_guid, int>   m_RunningTypes;                    // how many compiles of each type are picked and not ended
            // While libraries load (OpenProject, EnsureLibraryLoaded: load_scope) no compilation starts: what the scan queues waits in m_Queue, and the
            // compilation job is submitted when the last load ends. A job waiting for its own tasks runs other jobs meanwhile (xscheduler::task_group::join),
            // so the scan's job would run compiles, and those wait for the library database the load holds (the startup deadlock)
            std::atomic_int                                 m_LoadsInProgress       = { 0 };
            std::atomic_bool                                m_bStartWhenLoaded      = { false };
            lock_queue                                      m_Queue                 = {};
            failed_container                                m_Failed                = {};
            compiling_list                                  m_Compiling             = {};
            historical                                      m_Historical            = {};
            compilation_job                                 m_CompilationJob        = {*this};


            instance(library_mgr& LibMgr ) : m_LibraryMgr{ LibMgr }
            {
            }

            // The compilation orders: one from the moment a resource is queued until its compile ends (the log is the order's state: QUEUED, COMPILING, the result).
            // The manager is the one that knows them, so an editor that was closed and opened again finds the order of its resource still there.
            using orders = order_registry<historical_entry::log, library::guid>;
            orders                                  m_Orders;
            // The trees that are done (a copy of each, the newest last): what the Compilation tab shows after the order is over
            std::mutex                              m_TreesMutex;
            std::deque<orders::tree_done>           m_Trees;
            static constexpr std::size_t            k_MaxTrees = 100;

            // A resource editor's Feedback asks the Compilation tab to show the compile of its resource (the instance guid; 0: nothing asked): the tab takes it
            std::atomic<std::uint64_t>              m_FocusInstance = { 0 };

            // What the Compilation tab was last told about the errors of a descriptor (by instance guid): the same errors are said once, until a compile of it is queued
            std::mutex                                          m_ValidationMutex;
            std::unordered_map<std::uint64_t, std::string>      m_LastValidation;

            // The order the worker of this thread is running (0 on any other thread): a virtual resource queued while it runs - by the end of its owner's compile, or
            // of an earlier virtual resource of the chain - is part of its tree
            static std::uint64_t& CurrentOrder() noexcept { static thread_local std::uint64_t Order = 0; return Order; }

            // A virtual (generated) resource is part of the run of its owner while that run is open - whoever queued it: the compile of the owner as it ends, or the file watcher
            // a moment later when it sees the files the owner wrote. Otherwise it is part of the run of the worker that queues it, or of none.
            std::uint64_t NewOrder(const xresource::full_guid& Guid, const library::guid& Library, bool bVirtual, const xresource::full_guid& Owner) noexcept
            {
                { std::scoped_lock Lk(m_ValidationMutex); m_LastValidation.erase(Guid.m_Instance.m_Value); }        // a compile now: what the errors said is old
                std::uint64_t Parent = 0;
                if (bVirtual)
                {
                    if (Owner != Guid)
                        if (auto OwnerLog = m_Orders.FindOpen(Owner)) { xcontainer::lock::scope Lk(*OwnerLog); Parent = OwnerLog->get().m_Order; }
                    if (!Parent) Parent = CurrentOrder();
                }
                return m_Orders.New(Guid, Library, Parent, [](historical_entry::log& Log, std::uint64_t Order)
                {
                    xcontainer::lock::scope LogLock(Log);
                    Log.get().m_Result = historical_entry::result::QUEUED;
                    Log.get().m_Order  = Order;
                    Log.get().m_Queued = std::chrono::steady_clock::now();
                });
            }

            std::shared_ptr<historical_entry::log> FindOrder(std::uint64_t Order) noexcept                  { return m_Orders.Find(Order); }
            std::shared_ptr<historical_entry::log> FindOpenOrder(const xresource::full_guid& Guid) noexcept { return m_Orders.FindOpen(Guid); }

            // A load of libraries (nested ones count once): the compilation asked for meanwhile starts when the last one ends
            struct load_scope
            {
                explicit load_scope(instance& Instance) noexcept : m_Instance{ Instance } { ++m_Instance.m_LoadsInProgress; }
                ~load_scope() { if (--m_Instance.m_LoadsInProgress == 0 && m_Instance.m_bStartWhenLoaded.exchange(false)) m_Instance.StartCompilation(); }
                load_scope(const load_scope&) = delete;
                load_scope& operator=(const load_scope&) = delete;
                instance& m_Instance;
            };

            // The editor is closing: nothing new starts, and the dispatcher and the compiles it picked end before the libraries they write into go
            // (they are destroyed after this; a worker still in TypeEnded or in a library's database then was the crash at exit). CancelAll first ends
            // the compiler processes, so this waits for the threads that ran them only.
            void StopAndWait(std::chrono::milliseconds MaxWait) noexcept
            {
                m_bRunning.store(false);
                const auto End = std::chrono::steady_clock::now() + MaxWait;
                while ((m_isCompiling.load() || m_Dispatched.load() > 0) && std::chrono::steady_clock::now() < End)
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }

            void TypeStarted(xresource::type_guid Type) noexcept { std::scoped_lock Lk(m_RunningMutex); ++m_RunningTypes[Type]; }
            void TypeEnded(xresource::type_guid Type) noexcept   { std::scoped_lock Lk(m_RunningMutex); if (--m_RunningTypes[Type] <= 0) m_RunningTypes.erase(Type); }
            bool IsTypeRunning(xresource::type_guid Type) noexcept { std::scoped_lock Lk(m_RunningMutex); return m_RunningTypes.contains(Type); }

            // A compile that failed because what it is made from was not made yet (an anim package before its skeleton: the descriptor reads the skeleton's manifest)
            // wrote no dependencies, so nothing brought it back (C90). Each success of a type moves a counter; a failure keeps the counter when it started, and is
            // tried again when the queue empties if a type it runs after has had a success since (RetryFailedAfterUpstream). Once per such success: it converges
            std::uint64_t                                       m_SuccessSeq = 0;
            std::unordered_map<xresource::type_guid, std::uint64_t> m_LastSuccess;            // by type: m_SuccessSeq at its last success
            std::unordered_map<xresource::full_guid, std::uint64_t> m_FailedSince;            // by failed resource: m_SuccessSeq when its compile started
            std::uint64_t SuccessSeq() noexcept { std::scoped_lock Lk(m_RunningMutex); return m_SuccessSeq; }
            void NoteSuccess(xresource::type_guid Type) noexcept { std::scoped_lock Lk(m_RunningMutex); m_LastSuccess[Type] = ++m_SuccessSeq; }
            void NoteFailure(xresource::full_guid Guid, std::uint64_t StartSeq) noexcept { std::scoped_lock Lk(m_RunningMutex); m_FailedSince[Guid] = StartSeq; }

            void AllocateQueues( int Count )
            {
                xcontainer::lock::scope Lk(m_Queue);

                // Idempotent: asking for the levels again (a second plugin group, a reopened project) never adds levels, which would shift the
                // priority of the entries already waiting in them. The vector only ever grows, so a walker holding an index stays valid.
                auto& QueueList = m_Queue.get();
                while (QueueList.size() < static_cast<std::size_t>(Count)) QueueList.emplace_back();
            }

            void PauseCompilation( bool bPause )
            {
                m_PauseCompilation.store(bPause);
            }

            bool ContinueCompiling() const
            {
                return (m_ManualCompilationTemp.load(std::memory_order_relaxed) ^ m_AutoCompilation.load(std::memory_order_relaxed))
                    && (m_bRunning.load(std::memory_order_relaxed))
                    && !m_PauseCompilation.load(std::memory_order_relaxed);
            }

            void StartCompilation()
            {
                // Libraries are loading (load_scope): started when the last load ends. Asked again after the flag is set, so a load that ended meanwhile is not missed
                if (m_LoadsInProgress.load() > 0)
                {
                    m_bStartWhenLoaded.store(true);
                    if (m_LoadsInProgress.load() > 0) return;
                }

                // Was "if (not m_isCompiling) { ...; m_isCompiling = true; ...; SubmitJob(...); }" -
                // a plain check-then-set on an atomic<bool> is NOT atomic as a WHOLE: two callers can
                // both observe m_isCompiling==false before either sets it, and both reach SubmitJob
                // on the SAME m_CompilationJob - the scheduler asserts ("Job already submitted to a
                // system") the moment the second one calls SubmitJob while the first's m_pSystem is
                // still set. This is a real, reachable race: StartCompilation() is called once per
                // queued entry from AddToCompilationQueueIfNeeded(), which runs on the file-monitor's
                // OWN background thread (one thread per watched path, see file_monitor_changes) - two
                // files changing close together (e.g. a font and its cascaded virtual texture) can
                // have two different watcher threads call this concurrently. compare_exchange_strong
                // makes the false->true claim atomic, so only one caller ever proceeds past it.
                bool Expected = false;
                if (!m_isCompiling.compare_exchange_strong(Expected, true))
                    return;

                if (not ContinueCompiling())
                {
                    m_isCompiling = false;
                    return;
                }

                // Ok let us wake up the master (may or may not be sleeping)
                if (m_AutoCompilation.load(std::memory_order_relaxed) ) m_ManualCompilationTemp.store(false);
                else m_ManualCompilationTemp.store(true);

                xscheduler::g_System.SubmitJob(m_CompilationJob);
            }
        };

        //==========================================================================================================

        inline void ConsoleCompliantString
            ( historical_entry::communication&  Communication
            , std::size_t&                      OldLength
            , std::size_t&                      LastLinePos
            , const std::string_view            NewChunk
            ) noexcept
        {
            std::string&    CurrentBuffer   = Communication.m_Log;
            auto            NewLength       = CurrentBuffer.length() + NewChunk.size();

            CurrentBuffer.append(NewChunk.data(), NewChunk.size());

            //
            // Check for "[warning]" in the tail of the buffer (last N characters)
            //
            constexpr std::string_view  keyword         = "[warning]";
            constexpr size_t            keyword_len     = keyword.length();

            if (NewLength >= keyword_len) 
            {
                auto search_start = CurrentBuffer.end() - std::min(NewLength, keyword_len * 2); // search a bit more than keyword length
                auto it = std::search
                    ( search_start
                    , CurrentBuffer.end()
                    , keyword.begin()
                    , keyword.end()
                    , [](char ch1, char ch2)
                    {
                       return std::tolower(ch1) == std::tolower(ch2);
                    });

                if (it != CurrentBuffer.end()) 
                {
                    Communication.m_Result = historical_entry::result::COMPILING_WARNINGS; 
                }
            }

            //
            // Handle carriage returns like a console
            //
            for (auto i = OldLength; i < NewLength; ++i)
            {
                if (CurrentBuffer[i] == '\r')
                {
                    if ((i + 1) != NewLength)
                    {
                        if (CurrentBuffer[i + 1] == '\n') continue;
                    }
                    else
                    {
                        NewLength -= 1;
                        break;
                    }

                    auto ToErase = i - LastLinePos + 1;
                    CurrentBuffer.erase(LastLinePos, ToErase);
                    NewLength -= ToErase;
                    i = LastLinePos;

                    while (LastLinePos > 0)
                    {
                        if (CurrentBuffer[LastLinePos] == '\n')
                        {
                            LastLinePos++;
                            break;
                        }
                        LastLinePos--;
                    }
                }
                else if (CurrentBuffer[i] == '\n')
                {
                    LastLinePos = i + 1;
                }
            }

            OldLength = NewLength;
        }


        //------------------------------------------------------------------------------------------------

        // Every compiler runs in a job object of its own (the compiler and every process it starts): ending the job ends the whole tree, and a job
        // kills what is in it when its last handle closes, so no compiler outlives the editor, however the editor ends (KILL_ON_JOB_CLOSE)
        struct running_jobs
        {
            std::mutex                  m_Mutex;
            std::unordered_set<HANDLE>  m_Jobs;
            bool                        m_bShutdown = false;    // CancelAll: what starts from now on is cancelled at once
        };
        inline running_jobs& RunningJobs() noexcept { static running_jobs Jobs; return Jobs; }

        // A resource whose compile has not succeeded: a small file beside its log, from before its compiler starts until it succeeds. An editor closed (or that crashed)
        // while a compiler was writing leaves a compiled file that is there and new, but empty or half: with the mark it counts as not compiled, and compiles again at
        // the next start. SubPath: "Type\\XX\\YY\\GUID", as the log's folder
        inline std::filesystem::path UnfinishedMark(std::wstring_view ProjectPath, std::wstring_view SubPath) noexcept
        {
            while (!SubPath.empty() && (SubPath.front() == L'\\' || SubPath.front() == L'/')) SubPath.remove_prefix(1);
            return std::format(L"{}/Cache/Resources/Logs/{}.log/unfinished", ProjectPath, SubPath);
        }

        // The Cancel button: the compile of this log stops (a queued one as soon as it starts); its result becomes CANCELLED
        inline void RequestCancel(historical_entry::log& Log) noexcept
        {
            xcontainer::lock::scope lock(Log);
            Log.get().m_bCancel = true;
        }

        // The editor is closing: every running compiler is ended now, and any that would start is cancelled
        inline void CancelAll() noexcept
        {
            auto& Jobs = RunningJobs();
            std::scoped_lock lock(Jobs.m_Mutex);
            Jobs.m_bShutdown = true;
            for (HANDLE hJob : Jobs.m_Jobs) TerminateJobObject(hJob, 1);
        }

        static void RunCommandLine
            ( const std::wstring&     WStrCommanLine
            , historical_entry::log&  CompilerFeedback
            , const bool              bOutputInConsole
            )
        {
            {
                xcontainer::lock::scope lock(CompilerFeedback);
                std::scoped_lock        lockJobs(RunningJobs().m_Mutex);
                if (CompilerFeedback.get().m_bCancel || RunningJobs().m_bShutdown)
                {
                    CompilerFeedback.get().m_Log    = "[CANCELLED] before the compiler started\n";
                    CompilerFeedback.get().m_Result = historical_entry::result::CANCELLED;
                    return;
                }
            }

            SECURITY_ATTRIBUTES saAttr;
            saAttr.nLength              = sizeof(SECURITY_ATTRIBUTES);
            saAttr.bInheritHandle       = TRUE;
            saAttr.lpSecurityDescriptor = NULL;

            HANDLE hChildStd_OUT_Rd = NULL;
            HANDLE hChildStd_OUT_Wr = NULL;
            if (!CreatePipe(&hChildStd_OUT_Rd, &hChildStd_OUT_Wr, &saAttr, 0))
                throw std::runtime_error("Stdout pipe creation failed");

            // Close both pipe ends before throwing, otherwise each failed launch leaks them
            // (a missing compiler executable is retried, which used to exhaust the fd/handle table)
            auto ClosePipe = [&]
            {
                CloseHandle(hChildStd_OUT_Wr);
                CloseHandle(hChildStd_OUT_Rd);
            };

            if (!SetHandleInformation(hChildStd_OUT_Rd, HANDLE_FLAG_INHERIT, 0))
            {
                ClosePipe();
                throw std::runtime_error("Stdout SetHandleInformation failed");
            }

            STARTUPINFO siStartInfo;
            ZeroMemory(&siStartInfo, sizeof(STARTUPINFO));
            siStartInfo.cb          = sizeof(STARTUPINFO);
            siStartInfo.hStdError   = hChildStd_OUT_Wr;
            siStartInfo.hStdOutput  = hChildStd_OUT_Wr;
            siStartInfo.dwFlags    |= STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
            siStartInfo.wShowWindow = SW_HIDE;

            PROCESS_INFORMATION piProcInfo;
            ZeroMemory(&piProcInfo, sizeof(PROCESS_INFORMATION));

            // The job of the compiler (see running_jobs). Without one (it could not be made) the compiler still runs, it just cannot be cancelled as a tree
            HANDLE hJob = CreateJobObjectW(NULL, NULL);
            if (hJob)
            {
                JOBOBJECT_EXTENDED_LIMIT_INFORMATION Limits = {};
                Limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
                SetInformationJobObject(hJob, JobObjectExtendedLimitInformation, &Limits, sizeof(Limits));
            }

            if (!CreateProcess(
                NULL,
                const_cast<LPWSTR>(WStrCommanLine.c_str()), // Command line
                NULL,           // Process handle not inheritable
                NULL,           // Thread handle not inheritable
                TRUE,           // Set handle inheritance to TRUE
                DETACHED_PROCESS | BELOW_NORMAL_PRIORITY_CLASS | CREATE_SUSPENDED,     // suspended until it is in its job: nothing it starts escapes the job
                NULL,           // Use parent's environment block
                NULL,           // Use parent's starting directory
                &siStartInfo,   // Pointer to STARTUPINFO structure
                &piProcInfo))   // Pointer to PROCESS_INFORMATION structure
            {
                const DWORD Error = GetLastError();
                ClosePipe();
                if (hJob) CloseHandle(hJob);
                throw std::runtime_error(std::format("CreateProcess failed (Windows error {})", Error));
            }
            if (hJob && !AssignProcessToJobObject(hJob, piProcInfo.hProcess)) { CloseHandle(hJob); hJob = NULL; }
            if (hJob)
            {
                std::scoped_lock lock(RunningJobs().m_Mutex);
                RunningJobs().m_Jobs.insert(hJob);
                if (RunningJobs().m_bShutdown) TerminateJobObject(hJob, 1);
            }
            ResumeThread(piProcInfo.hThread);
            bool bCancelled = false;

            DWORD                   dwRead;
            std::array<CHAR, 16>    chBuf;
            std::size_t             LastLine = 0;
            std::size_t             OldLength = 0;
            {
                // Clear the feedback string
                xcontainer::lock::scope lock(CompilerFeedback);
                CompilerFeedback.get().m_Log.clear();
            }

            while (true)
            {
                // Cancel (the button, or the editor closing): the compiler's whole tree ends
                {
                    bool bCancel;
                    {
                        xcontainer::lock::scope lock(CompilerFeedback);
                        bCancel = CompilerFeedback.get().m_bCancel;
                    }
                    if (!bCancel) { std::scoped_lock lock(RunningJobs().m_Mutex); bCancel = RunningJobs().m_bShutdown; }
                    if (bCancel)
                    {
                        if (hJob) TerminateJobObject(hJob, 1);
                        else      TerminateProcess(piProcInfo.hProcess, 1);
                        WaitForSingleObject(piProcInfo.hProcess, 5000);
                        bCancelled = true;
                        break;
                    }
                }

                dwRead = 0;
                if (!PeekNamedPipe(hChildStd_OUT_Rd, NULL, 0, NULL, &dwRead, NULL))
                    break;

                if (dwRead)
                {                 // yes we do, so read it and print out to the edit ctrl
                    if (!ReadFile(hChildStd_OUT_Rd, chBuf.data(), static_cast<DWORD>(chBuf.size()), &dwRead, NULL))
                        break;

                    //
                    // Update the global variable with the compiler feedback
                    //
                    {
                        xcontainer::lock::scope lock(CompilerFeedback);
                        ConsoleCompliantString(CompilerFeedback.get(), OldLength, LastLine, { chBuf.data(), dwRead });
                    }

                    //
                    // Update the actual console... (if we want to)
                    //
                    if (bOutputInConsole)
                    {
                        std::cout.write(chBuf.data(), dwRead);
                        std::cout.flush();
                    }
                }
                else
                {
                    // no we don't have anything in the buffer
                    // maybe the program exited
                    if (WaitForSingleObject(piProcInfo.hProcess, 0) == WAIT_OBJECT_0)
                        break;        // so we should exit too

                    // Sleep a little bit so that we don't hog the CPU
                    Sleep(200);
                }

                // continue otherwise
            }

            // How the compiler ended (an exit code, or the NTSTATUS of a crash such as c00000fd): told with a failure, below; success is the success line alone
            DWORD ExitCode = 0;
            if (!bCancelled)
            {
                WaitForSingleObject(piProcInfo.hProcess, 10000);        // the loop also ends when the pipe breaks: the process is about to end
                if (!GetExitCodeProcess(piProcInfo.hProcess, &ExitCode)) ExitCode = 0;
            }

            CloseHandle(piProcInfo.hProcess);
            CloseHandle(piProcInfo.hThread);
            if (hJob)
            {
                {
                    std::scoped_lock lock(RunningJobs().m_Mutex);
                    RunningJobs().m_Jobs.erase(hJob);
                }
                CloseHandle(hJob);      // what the compiler left running ends with it (KILL_ON_JOB_CLOSE)
            }

            // Close the pipe when done
            CloseHandle(hChildStd_OUT_Wr);
            CloseHandle(hChildStd_OUT_Rd);

            //
            // Check if we were successful
            //
            {
                xcontainer::lock::scope lock(CompilerFeedback);

                if (bCancelled)
                {
                    CompilerFeedback.get().m_Log   += "\n[CANCELLED] the compile was stopped: the compiler and what it started were ended\n";
                    CompilerFeedback.get().m_Result = historical_entry::result::CANCELLED;
                }
                else if (xstrtool::findI(CompilerFeedback.get().m_Log, "[COMPILATION_SUCCESS]") != std::string::npos)
                {
                    if (CompilerFeedback.get().m_Result == historical_entry::result::COMPILING_WARNINGS )
                    {
                        CompilerFeedback.get().m_Result = historical_entry::result::SUCCESS_WARNINGS;
                    }
                    else
                    {
                        // Nothing to report so let us just tell the user everything is cool...
                        CompilerFeedback.get().m_Result = historical_entry::result::SUCCESS;
                    }
                }
                else
                {
                    // No success line (that line alone says success): a failure. What the process ended with says why: its exit code, or the NTSTATUS of a crash
                    const auto Name = [](DWORD Code) -> const char*
                    {
                        switch (Code)
                        {
                        case 0:             return "it ended normally without printing its success line";
                        case STILL_ACTIVE:  return "still running after the output ended";
                        case 0xC0000005:    return "crash: access violation";
                        case 0xC00000FD:    return "crash: stack overflow";
                        case 0xC0000409:    return "crash: stack buffer overrun / fail fast (abort, an unhandled C++ exception or a failed check)";
                        case 0xC0000374:    return "crash: heap corruption";
                        case 0xC0000094:    return "crash: integer divide by zero";
                        case 0xC000001D:    return "crash: illegal instruction";
                        case 0xC0000017:    return "crash: out of memory";
                        case 0xC0000135:    return "a DLL it needs was not found";
                        case 0xC000013A:    return "terminated (Ctrl+C)";
                        case 0x80000003:    return "crash: breakpoint (an assert)";
                        default:            return (Code & 0xC0000000) == 0xC0000000 ? "crash" : "the compiler reported an error";
                        }
                    };
                    if (!CompilerFeedback.get().m_Log.empty() && CompilerFeedback.get().m_Log.back() != '\n') CompilerFeedback.get().m_Log += '\n';
                    CompilerFeedback.get().m_Log   += std::format("[Error] The compile failed: the compiler exited with code 0x{:08X} ({})\n", ExitCode, Name(ExitCode));
                    CompilerFeedback.get().m_Result = historical_entry::result::FAILURE;
                }
            }
        }
    }

    struct file_monitor_changes;
    struct library_db
    {
        // Canonical write-lock acquisition order for this library's maps, enforced in debug builds via
        // unordered_lockless_map::SetDebugLockLevel (see xcontainer_unordered_lockless_map.h's
        // debug_lock_order_stack) - a lock at a lower level must never be acquired while a lock at a
        // higher level is already held on the same thread. AssetDataBase must always be the INNERMOST/
        // LAST lock taken - it may be acquired while InfoByType/InfoData are already held (that's
        // CompilingThreadWorker's and EmptyTrashcan's own order), but InfoByType/InfoData must never be
        // acquired while AssetDataBase is already held. MonitorAssetFileChangesPerPath used to invert
        // that (AssetDataBase held outer/first, InfoByType/InfoData nested inner/second) - a real,
        // reachable deadlock given the two threads run concurrently and the underlying lock has no
        // timeout - fixed by flattening that function so it never holds AssetDataBase and InfoData/
        // InfoByType at the same time at all (see its own comment).
        //
        // InfoByType and InfoData deliberately SHARE one level: several call sites (EmptyTrashcan,
        // MoveDescriptor, MoveToTrash/MoveFromTrashTo) legitimately nest a second InfoByType->InfoData
        // pair (a different type/instance - e.g. a child's or parent's) INSIDE an already-held InfoData
        // write, to cascade a rename/move/delete to a related node. That nesting is reviewed, fixed-order,
        // and not the bug this mechanism exists to catch (the asset-mgr locking audit explicitly flagged
        // it as a separate, lower-priority hygiene item, not a demonstrated second bug) - giving them
        // different levels would make the tracker fire on that already-correct code. What actually must
        // never happen is AssetDataBase getting mixed into that nesting at all.
        //
        // That multi-key InfoData nesting (EmptyTrashcan, MoveToTrash, MoveFromTrashTo, MoveDescriptor -
        // see each function's own comment for its exact order) is safe ONLY because all four are
        // confirmed UI-thread-only, and every background writer that touches InfoData
        // (CompilingThreadWorker, getInfo/getNodeInfo) only ever holds ONE InfoData key at a time - so
        // there is no second thread that could hold any of these same keys in the opposite order
        // concurrently. The four functions do NOT all agree with each other on relative order (e.g.
        // MoveDescriptor does source->target->parent, EmptyTrashcan does self->child->parent-of-child) -
        // that is fine today only because they can never race each other or a background thread. If a
        // background thread (or a second UI-like thread) is ever given multi-key InfoData access,
        // either unify these four to one fixed relative order or flatten them (same pattern as
        // MonitorAssetFileChangesPerPath's own fix) BEFORE that lands - don't assume this stays safe.
        static constexpr int k_LockLevel_InfoByType = 1;
        static constexpr int k_LockLevel_InfoData   = 1;
        static constexpr int k_LockLevel_Asset      = 2;

        struct resource_dep
        {
            bool                                m_bRecompileOnChange;                           // Whenever this resource changes I need to get rebuild...
            xresource::full_guid                m_gResource;
        };

        struct info_node
        {
            enum class state : std::uint8_t
            { IDLE
            , BEEN_EDITED
            , WAITING_TO_COMPILE
            , BEEN_EDITED_WAITING_TO_COMPILE
            , COMPILING
            , BEEN_EDITED_COMPILING
            , ERRORS
            , BEEN_EDITED_ERRORS
            };

            std::wstring                        m_Path              = {};           // Full path to the info.txt
            xresource_pipeline::info            m_Info              = {};           // Officially the info
            std::vector<xresource::full_guid>   m_lChildLinks       = {};           // Quick way to determine how many other resources have us as a dependency
            xresource_pipeline::dependencies    m_Dependencies      = {};           // List of the dependencies for the resource
            int                                 m_InfoChangeCount   = 0;            // This helped us know when an info has changed...
            std::filesystem::file_time_type     m_InfoReadTime      = NoFileTime();           // When was the info read last 
            std::filesystem::file_time_type     m_InfoTime          = NoFileTime();           // When was last time the info got modified
            std::filesystem::file_time_type     m_DescriptorTime    = NoFileTime();           // When was last time the descriptor got modified
            std::filesystem::file_time_type     m_ResourceTime      = NoFileTime();           // When was last time the descriptor got modified
            std::filesystem::file_time_type     m_NewestDependencyTime = NoFileTime();        // From all its dependencies which is the newest of them all...
            std::filesystem::file_time_type     m_CompileStarted    = NoFileTime();           // When the last compile of it began (see RetryFailedIfInputsChanged)
            std::filesystem::file_time_type     m_CancelledAt       = NoFileTime();           // When a compile of it was cancelled before it started: what was saved before that is not queued again (a file event that comes late), what changes after is
            bool                                m_bHasDescriptor    = {};           // tells the system if it has a descriptor.txt
            bool                                m_bHasResource      = {};           // tells if the resource has been compiled or not
            bool                                m_bHasDependencies  = {};           // Tells if it has a dependency file
            state                               m_State             = state::IDLE;  // The state of this resource

            void clear()
            {
                m_lChildLinks.clear();
                m_Dependencies.clear();
                m_State             = state::IDLE;
                m_InfoChangeCount   = 0;
                m_bHasDescriptor    = false;
                m_bHasResource      = false;
                m_bHasDependencies  = false;
                m_InfoReadTime      = NoFileTime();
                m_InfoTime          = NoFileTime();
                m_DescriptorTime    = NoFileTime();
                m_ResourceTime      = NoFileTime();
                m_NewestDependencyTime = NoFileTime();
                m_CompileStarted    = NoFileTime();
                m_CancelledAt       = NoFileTime();
            }
        };

        struct asset
        {
            std::wstring                            m_Path;                         // Path to the asset relative to the library 
            std::filesystem::file_time_type         m_LastWriteTime;                // When was the info read last
            std::vector<xresource::full_guid>       m_lChildLinks;                  // Links of resources using this asset... (typically just one)
        };

        struct info_db
        {
            using map = xcontainer::unordered_lockless_map<xresource::instance_guid, library_db::info_node>;
            xresource::type_guid    m_TypeGUID              = {};
            map                     m_InfoDataBase          = {};

            // One info_db is created per resource type, lazily, at several call sites - tag here so
            // every instance is covered regardless of where it gets constructed.
            info_db() noexcept { m_InfoDataBase.SetDebugLockLevel(k_LockLevel_InfoData); }
        };

        void clear()
        {
            m_InfoByTypeDataBase.clear();
        }

        library_db(compilation::instance& Compilation )
            : m_CompilationInstance{ Compilation }
        {
            m_InfoByTypeDataBase.SetDebugLockLevel(k_LockLevel_InfoByType);
            m_AssetDataBase.SetDebugLockLevel(k_LockLevel_Asset);
        }

        inline int getQueueIndexFromType(xresource::type_guid Type) const;

        // Whether the plugin for this resource type has no compiler configured in its Plugin.config
        // (e.g. Folder, Level, Scene) - defined out-of-line further down (same reason
        // getQueueIndexFromType is: it needs library_mgr's complete type, which isn't available yet
        // at this point in the header).
        inline bool HasNoCompiler(xresource::type_guid Type) const;

        // When the compiler of this resource type was built (its executable's last write time): the one CompilingThreadWorker would run - the configuration the
        // user asked for, or the other one when only that is configured. NoFileTime() when the type has no compiler or the executable is not there.
        std::filesystem::file_time_type CompilerTime(xresource::type_guid Type) const;

        // bForce: queue it even when its timestamps say it is up to date (RecompileAllResources) - the rest of the rules (no compiler, already queued) still apply.
        // bAllowUnused: a virtual resource nothing lists is queued too (the Compile button of its editor: see virtual_chain::IsBlocked)
        bool AddToCompilationQueueIfNeeded( const info_db& InfoTypeDB, info_node& InfoNode, bool bForce = false, bool bAllowUnused = false) const
        {
            //NOTE: If a node is "deleted" should we let it compile???

            // Descriptor-only resource types (no compiler configured in Plugin.config, e.g. Level/
            // Scene) never get queued - without this, a real Descriptor.txt for such a type would
            // still get queued purely on timestamp, then fail with an empty compiler command line,
            // showing a perpetual red "Failed" badge for a resource that was never meant to compile.
            if (HasNoCompiler(InfoNode.m_Info.m_Guid.m_Type))
            {
                return false;
            }

            // A virtual resource waits for its owner and for the ones before it in the chain, and is never compiled when unused (IsBlockedVirtual)
            if (IsBlockedVirtual(InfoNode, bForce, bAllowUnused))
            {
                return false;
            }
            if (IsVirtual(InfoNode) && TakeForceWhenFree(InfoNode.m_Info.m_Guid)) bForce = true;

            // Cancelled by the user before it started: the file events of what was saved before that (they arrive when they arrive) do not bring it back.
            // Something that changed after the cancel does, and so does a forced compile (the Compile button, Recompile All).
            if (!bForce && InfoNode.m_CancelledAt != NoFileTime() && InfoNode.m_DescriptorTime <= InfoNode.m_CancelledAt && InfoNode.m_NewestDependencyTime <= InfoNode.m_CancelledAt)
            {
                return false;
            }

            // Already compiling, OR already sitting in the queue waiting to compile - never push a
            // second entry for the same resource. REAL BUG FOUND LIVE (2026-09-11): this used to only
            // exclude COMPILING/BEEN_EDITED_COMPILING, so calling this again while a resource was
            // still WAITING_TO_COMPILE (queued but not yet popped by a worker - e.g. two file-watcher
            // events close together, or RecompileAllResources() racing a resource that was already
            // stale) pushed a SECOND queue entry for the exact same guid. Two workers then compiled
            // the same resource concurrently and one hung indefinitely (contending over the same
            // output file) - which in turn froze compilation_job::OnRun()'s own "wait for in-flight
            // workers" loop forever, since that loop had no way to notice a request to stop while
            // waiting (see that loop's own fix). Pause/Resume looked broken because the master job
            // never got a chance to re-check either.
            switch (InfoNode.m_State)
            {
                case library_db::info_node::state::COMPILING:
                case library_db::info_node::state::BEEN_EDITED_COMPILING:
                case library_db::info_node::state::WAITING_TO_COMPILE:
                case library_db::info_node::state::BEEN_EDITED_WAITING_TO_COMPILE:
                    return false;
                default:
                    break;
            }

            if (bForce || InfoNode.m_NewestDependencyTime > InfoNode.m_ResourceTime || InfoNode.m_DescriptorTime > InfoNode.m_ResourceTime)
                return QueueForCompilation(InfoNode);

            // The compiler is one of the things a resource is made from: a resource compiled by an older build of its compiler is stale. It must also be newer than
            // the last attempt (m_CompileStarted): a compile that failed leaves the resource time where it was, and without that test it would be tried again forever.
            if (const auto CompilerT = CompilerTime(InfoNode.m_Info.m_Guid.m_Type); CompilerT > InfoNode.m_ResourceTime && CompilerT > InfoNode.m_CompileStarted)
                return QueueForCompilation(InfoNode);

            return false;
        }

        // Puts the resource in the compilation queue (the caller has decided it needs it and that it is not already in there).
        bool QueueForCompilation( info_node& InfoNode ) const
        {
            if (InfoNode.m_State == library_db::info_node::state::BEEN_EDITED) InfoNode.m_State = library_db::info_node::state::BEEN_EDITED_WAITING_TO_COMPILE;
            else InfoNode.m_State = library_db::info_node::state::WAITING_TO_COMPILE;

            compilation::entry QueueEntry;
            QueueEntry.m_FullGuid = InfoNode.m_Info.m_Guid;
            QueueEntry.m_gLibrary = m_Library.m_GUID;
            QueueEntry.m_Order    = m_CompilationInstance.NewOrder(InfoNode.m_Info.m_Guid, m_Library.m_GUID, IsVirtual(InfoNode), IsVirtual(InfoNode) ? RootOwner(InfoNode.m_Info.m_Guid) : InfoNode.m_Info.m_Guid);
            // A virtual resource runs in the group of its owner (right after it), not in the group of its own type
            QueueEntry.m_Priority = getQueueIndexFromType(IsVirtual(InfoNode) ? RootOwner(InfoNode.m_Info.m_Guid).m_Type : InfoNode.m_Info.m_Guid.m_Type);
            m_Chain.Queued(InfoNode.m_Info.m_Guid);

            // Insert the entry in the queue
            {
                // The writer lock: push changes the queue, and std::as_const here took the READER lock, the same one the compilation job holds while it pops
                // (TSan: a data race between this push and queue::pop).
                xcontainer::lock::scope Lk(m_CompilationInstance.m_Queue);
                m_CompilationInstance.m_Queue.get()[QueueEntry.m_Priority].push(std::move(QueueEntry));
            }
            m_CompilationInstance.StartCompilation();

            return true;
        }

        // A compile that FAILED is tried again when something it is made from changed after it began. An edit that came while it was running found the resource busy and was
        // ignored (a successful compile looks again when it ends; this is the same for a failed one), and the resource time cannot tell: a failed compile does not move it, so the
        // moment the attempt began is what the inputs are compared with. A compile that failed on inputs that did not change would fail again, so it is not run again.
        bool RetryFailedIfInputsChanged( info_node& InfoNode ) const
        {
            if (HasNoCompiler(InfoNode.m_Info.m_Guid.m_Type)) return false;
            return InputsChangedSinceCompile(InfoNode) && QueueForCompilation(InfoNode);
        }

        // Whether something it is made from (its descriptor, a file, its compiler) changed after its last compile began
        bool InputsChangedSinceCompile( const info_node& InfoNode ) const
        {
            return InfoNode.m_NewestDependencyTime > InfoNode.m_CompileStarted || InfoNode.m_DescriptorTime > InfoNode.m_CompileStarted
                || CompilerTime(InfoNode.m_Info.m_Guid.m_Type) > InfoNode.m_CompileStarted;
        }

        using map_type_to_infodb        = xcontainer::unordered_lockless_map<xresource::type_guid, std::unique_ptr<library_db::info_db>>;
        using map_assetpath_to_asset    = xcontainer::unordered_lockless_map<std::wstring, asset>;

        // Multi-library loading (Phase A, "Multi-library project model" plan section) - same
        // state-machine-plus-recursion shape xecs::scene::details::EnsureLoaded already proves out
        // for Scene/m_ParentScenes, ported to Library/m_ParentLibraries: WaitingForParents ->
        // Loading -> Active for a normal open, and revisiting a library still WaitingForParents/
        // Loading during its own open IS a live dependency cycle, not a separate check. Residency is
        // reference-counted the same way scenes are - m_ExplicitRequests (only bumped by a
        // top-level, user/project-membership-driven open) and m_DependentLibraryCount (bumped by a
        // DEPENDENT library pulling this one in) both have to hit zero before this library is a
        // candidate for unload; nothing currently unloads a library mid-session (OpenProject/
        // CloseProject remain whole-project operations), so today these only matter for detecting
        // cycles and knowing why a library is resident - actual per-library unload is a real future
        // step, not implemented by this pass.
        enum class residency_state : std::uint8_t { Unloaded, WaitingForParents, Loading, Active, Failed };
        residency_state                         m_ResidencyState                    = residency_state::Unloaded;
        int                                      m_ExplicitRequests                  = 0;
        int                                      m_DependentLibraryCount             = 0;

        // Depot-link LIVE validation outcome (Phase B, "Multi-library project model" plan section) -
        // runtime-only, never persisted (see library::m_DepotProviderId's own comment for why). Set by
        // whoever actually calls the provider (E29-only today, via ValidateDepotLink in
        // E29_SourceControlStatus.h - this field itself has zero provider/UI dependency, so any of the
        // other 7 examples could set it too without pulling anything new in). Unknown = never
        // validated this session (e.g. no source-control integration wired up, or not checked yet) -
        // deliberately distinct from NoProvider (checked, and this library genuinely isn't in any
        // depot the provider can see), so a UI can tell "haven't looked" apart from "looked, and it's
        // plain not tracked."
        enum class depot_link_state : std::uint8_t { Unknown, Confirmed, Mismatch, NoProvider };
        depot_link_state                        m_DepotLinkState                    = depot_link_state::Unknown;
        std::string                              m_DepotLinkDetail;                  // human-readable detail, populated only for Mismatch

        compilation::instance&                  m_CompilationInstance;
        std::unique_ptr<process_info_job>       m_pProcessInfoJob                   = {};
        library                                 m_Library                           = {};
        map_type_to_infodb                      m_InfoByTypeDataBase                = {};
        map_assetpath_to_asset                  m_AssetDataBase                     = {};
        std::unique_ptr<file_monitor_changes>   m_FileMonitorChanges                = {};

        // A virtual resource is a resource whose Info.txt links something that is not a folder as its parent: its owner (a resource may have
        // several parents, the trash tag is a folder too). It lives in Descriptors/ like every resource and is made by its owner's compiler.
        static bool IsVirtual( const info_node& Node ) noexcept
        {
            for (auto& L : Node.m_Info.m_RscLinks) if (L.m_Type != folder::type_guid_v) return true;
            return false;
        }

        // Who makes each virtual resource and the order of the chain (see xresource_editor_virtual_chain.h). A virtual resource nothing lists
        // (unused) stays on disk with its edits and is not compiled; the others run in the group of their owner, right after it.
        virtual_chain m_Chain;

        xresource::full_guid RootOwner( const xresource::full_guid Guid ) const noexcept { return m_Chain.RootOwner(Guid); }

        // The list of one resource changed from Old to New (Owner: the real resource at the top of its chain): returns the virtual resources
        // that nothing lists any more
        std::vector<xresource::full_guid> UpdateVirtualRefs(std::span<const xresource::full_guid> Old, std::span<const xresource::full_guid> New, const xresource::full_guid Owner) noexcept
        {
            return m_Chain.Update(Old, New, Owner);
        }

        // The virtual resources of an owner (all the chain), in the order they must compile
        std::vector<xresource::full_guid> VirtualsOf( const xresource::full_guid Owner ) const noexcept
        {
            return m_Chain.Of(Owner, [&](xresource::type_guid Type) { return getQueueIndexFromType(Type); });
        }

        // The resource ended its compile (or never began it): its virtual resources, and the ones after it in the chain, may queue
        void ReleaseBusy( const xresource::full_guid Guid ) noexcept { m_Chain.Released(Guid); }

        // A virtual resource that must not be queued now (see virtual_chain::IsBlocked)
        bool IsBlockedVirtual( const info_node& Node, const bool bForce, const bool bAllowUnused = false ) const noexcept
        {
            return IsVirtual(Node) && m_Chain.IsBlocked(Node.m_Info.m_Guid, bForce, [&](xresource::type_guid Type) { return getQueueIndexFromType(Type); }, bAllowUnused);
        }

        bool TakeForceWhenFree( const xresource::full_guid Guid ) const noexcept { return m_Chain.TakeForce(Guid); }
    };

    //================================================================================================

    // The watchers read the notifications of the OS on one thread and process them on another. ReadDirectoryChangesW only reports what happens while a read is
    // pending, so a watcher that processed an event before it read again lost the edits made in between (a descriptor saved twice in a row, the second time while
    // the first one was being queued for its compile): a stale resource that nothing ever noticed. The reader copies the batch and reads again at once.
    struct change_queue
    {
        std::mutex                      m_Mutex;
        std::condition_variable         m_Wake;
        std::deque<std::vector<char>>   m_Batches;
        bool                            m_bClosed = false;

        void Push(const void* pData, std::size_t Size)
        {
            {
                std::lock_guard Lock(m_Mutex);
                m_Batches.emplace_back(static_cast<const char*>(pData), static_cast<const char*>(pData) + Size);
            }
            m_Wake.notify_one();
        }
        void Close()
        {
            { std::lock_guard Lock(m_Mutex); m_bClosed = true; }
            m_Wake.notify_all();
        }
        bool Pop(std::vector<char>& Out)                // false when closed and everything was taken
        {
            std::unique_lock Lock(m_Mutex);
            m_Wake.wait(Lock, [&] { return !m_Batches.empty() || m_bClosed; });
            if (m_Batches.empty()) return false;
            Out = std::move(m_Batches.front());
            m_Batches.pop_front();
            return true;
        }
    };


    struct file_monitor_changes
    {
        asset_plugins_db&                                       m_AssetPluginsDB;
        library_db&                                             m_LibraryDB;
        std::atomic_bool                                        m_bRunning                   = true;
        std::vector<std::unique_ptr<std::thread>>               m_lMonitorAssetsThreads      = {};
        std::vector<std::unique_ptr<std::thread>>               m_lMonitorDescriptorsThreads = {};
        
        file_monitor_changes(asset_plugins_db& PlugInDB, library_db& LibDB )
            : m_AssetPluginsDB{ PlugInDB }
            , m_LibraryDB{ LibDB }
        {
            // NOTE: all paths for AssetFileChanges should be lower case because we do string compares, and it assumes all lower case
            // These are all the paths that an asset it allowed to be, from an asset perspective all other paths will be ignored.
            m_lMonitorAssetsThreads.emplace_back(std::make_unique<std::thread>(MonitorAssetFileChangesPerPath, std::ref(*this), std::wstring(L"cache/resources/logs")));
            m_lMonitorAssetsThreads.emplace_back(std::make_unique<std::thread>(MonitorAssetFileChangesPerPath, std::ref(*this), std::wstring(L"descriptors")));

            // This is the only asset path that users control all other ones are control by the system
            m_lMonitorAssetsThreads.emplace_back(std::make_unique<std::thread>(MonitorAssetFileChangesPerPath, std::ref(*this), std::wstring(L"assets")));

            // The engine's sources a resource may include (a material's shader includes the renderer's: cache/dependencies/xlionrender/src/shaders/...):
            // a running editor recompiles what includes a changed one, as it does at startup (its dependency times). Build output also changes in here
            // all the time - only the files some resource lists matter, the rest is ignored quietly
            m_lMonitorAssetsThreads.emplace_back(std::make_unique<std::thread>(MonitorAssetFileChangesPerPath, std::ref(*this), std::wstring(L"cache/dependencies")));

            // NOTE: Here casing does not matter...
            // These are all the paths where a descriptor can exist, all other paths will be ignored.
            m_lMonitorDescriptorsThreads.emplace_back(std::make_unique<std::thread>(MonitorResourceFileChangesPerPath, std::ref(*this), std::wstring(L"descriptors")));
        }

        ~file_monitor_changes()
        {
            if (m_bRunning)
            {
                m_bRunning.store(false);

                for( auto& E : m_lMonitorAssetsThreads)
                {
                    if( E )
                    {
                        if (BOOL cancel_result = CancelSynchronousIo(E->native_handle()); !cancel_result)
                        {
                            std::cerr << "Error canceling Asset watcher I/O: " << GetLastError() << '\n';
                        }
                        E->join();
                    }
                }

                for (auto& E : m_lMonitorDescriptorsThreads)
                {
                    if (BOOL cancel_result = CancelSynchronousIo(E->native_handle()); !cancel_result)
                    {
                        std::cerr << "Error canceling Resource Watcher I/O: " << GetLastError() << '\n';
                    }
                    E->join();
                }
            }
        }

        // A file counts as written when it changes in place or when another file is renamed onto its name (a save by rename: write a
        // temp, then replace); its removal, its old name and a new empty file are not writes
        static bool IsWrite( DWORD Action ) noexcept { return Action == FILE_ACTION_MODIFIED || Action == FILE_ACTION_RENAMED_NEW_NAME; }
        static FILE_NOTIFY_INFORMATION* Next( FILE_NOTIFY_INFORMATION* p ) noexcept
        {
            return p->NextEntryOffset ? reinterpret_cast<FILE_NOTIFY_INFORMATION*>(reinterpret_cast<char*>(p) + p->NextEntryOffset) : nullptr;
        }

        // Waits while a writer still has the file open (shares read and delete: an exclusive probe made the editor's own read right
        // after a save fail, Permission denied). false = the file is gone (renamed or deleted after its notice): it used to spin forever
        static bool WaitForReadAccess( const std::wstring& FullPath ) noexcept
        {
            for (;;)
            {
                HANDLE file_handle = CreateFileW( FullPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr );
                if (file_handle != INVALID_HANDLE_VALUE) { CloseHandle(file_handle); return true; }
                if (const auto Err = GetLastError(); Err == ERROR_FILE_NOT_FOUND || Err == ERROR_PATH_NOT_FOUND) return false;
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        }

        static void MonitorAssetFileChangesPerPath( file_monitor_changes& FileMonitorChanges, std::wstring_view AssetsPath )
        {
            const std::wstring Path = xstrtool::PathNormalizeCopy(std::format( L"{}/{}", FileMonitorChanges.m_LibraryDB.m_Library.m_Path, AssetsPath));

            // A new project has no cache/resources/logs yet: the watcher used to fail to open it and end, so for that whole session nothing that
            // depends on a compile log (a model on its material's template, an instance on its material's layout) was recompiled when it changed (C90)
            { std::error_code Ec; std::filesystem::create_directories(Path, Ec); }

            const HANDLE dir_handle = CreateFileW
                ( Path.c_str()
                , FILE_LIST_DIRECTORY
                , FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE
                , nullptr
                , OPEN_EXISTING
                , FILE_FLAG_BACKUP_SEMANTICS
                , nullptr
                );

            if (dir_handle == INVALID_HANDLE_VALUE) 
            {
                std::cerr << "Error opening directory: " << GetLastError() << '\n';
                return;
            }

            // Larger buffer for recursive monitoring
            auto buffer = std::make_unique<std::array<int64_t, 4096>>();
            DWORD bytes_returned;

            change_queue Changes;
            auto Process = [&](std::vector<char>& Batch)
            {
                FILE_NOTIFY_INFORMATION* notify_info = reinterpret_cast<FILE_NOTIFY_INFORMATION*>(Batch.data());
                while( notify_info && FileMonitorChanges.m_bRunning.load() )
                {
                    if (false == IsWrite(notify_info->Action)) { notify_info = Next(notify_info); continue; }

                    // Extract filename from notification
                    std::wstring file_path = std::format( L"{}/{}", AssetsPath, std::wstring_view( notify_info->FileName, notify_info->FileNameLength / sizeof(wchar_t)) );

                    // Make it lower case
                    std::ranges::transform(file_path, file_path.begin(), std::towlower);

                    // replace all the forward-slashes with the right ones...
                    std::ranges::replace(file_path, L'/', L'\\');

                    // Check to see if file is in our asset list
                    //
                    // Deliberately flattened, not nested: this used to hold the m_AssetDataBase write
                    // lock while ALSO taking m_InfoByTypeDataBase/m_InfoDataBase locks for the cascade
                    // below - the opposite nesting order CompilingThreadWorker and EmptyTrashcan both
                    // use (they lock InfoDataBase, then AssetDataBase). Two live background threads
                    // taking the SAME two locks in opposite order is a genuine, reachable deadlock (the
                    // underlying xcontainer lock is an untimed spin-wait - see
                    // xcontainer_unordered_lockless_map.h's LockWriteWaitInQueueIfWeHaveTo - so this
                    // would hang forever, not just stall). Fixed the same way the pre-existing comment
                    // a few hundred lines below (CompilingThreadWorker's own virtual-cascade deferral)
                    // already fixed an analogous re-entrancy bug: copy out what the cascade needs while
                    // still inside the Asset lock, let that lock release, THEN do the InfoDataBase
                    // writes with no AssetDataBase lock held at all - not just reordered, genuinely
                    // never-held-simultaneously, which is strictly safer than any fixed order.
                    //
                    // Split further, same spirit: the wait-for-read-access loop below is real OS I/O
                    // that can legitimately take a while (whatever wrote the file may still have it
                    // open) - it used to run entirely while still holding THIS asset's own key write
                    // lock, needlessly pinning anyone else that happens to want that same single key for
                    // the whole wait (not a cross-map deadlock like the one above, just an avoidable
                    // single-key stall). Fixed by reading the path under a short read lock, doing the
                    // wait with NO lock held at all, then taking a second short write lock only to stamp
                    // the result and copy what the cascade needs.
                    std::wstring FullPath;
                    const bool   bFoundAsset = FileMonitorChanges.m_LibraryDB.m_AssetDataBase.FindAsReadOnly( file_path, [&](const library_db::asset& Asset)
                    {
                        FullPath = std::format( L"{}/{}", FileMonitorChanges.m_LibraryDB.m_Library.m_Path, Asset.m_Path );
                    });

                    if (false == bFoundAsset)
                    {
                        if (AssetsPath == L"assets")        // (descriptors, logs and build output change files no asset owns all the time: one save logged dozens of lines)
                            std::wcout << L"File was modified but is not part of our asset list: " << file_path << L" In library " << FileMonitorChanges.m_LibraryDB.m_Library.m_Path << L"\n";
                    }
                    // Make sure the file still exists
                    else if ( std::error_code Ec; std::filesystem::exists(FullPath, Ec) == false || Ec )
                    {
                        std::wcout << L"Unable to find file: " << FullPath << L"\n";
                    }
                    // Wait until we have access to read - deliberately NO lock held while we wait, see this block's own top comment
                    else if (false == WaitForReadAccess(FullPath))
                    {
                        std::wcout << L"File went away before it could be read: " << FullPath << L"\n";
                    }
                    else
                    {
                        std::wcout << L"File was Updated: " << FullPath << L"\n";
                        const auto NewWriteTime = std::filesystem::last_write_time(FullPath);

                        std::vector<xresource::full_guid> ChildLinksCopy;
                        std::filesystem::file_time_type   NewLastWriteTime{};
                        bool                               bShouldCascade = false;

                        if ( false == FileMonitorChanges.m_LibraryDB.m_AssetDataBase.FindAsWrite( file_path, [&](library_db::asset& Asset)
                        {
                            Asset.m_LastWriteTime = NewWriteTime;

                            // Copy out, don't cascade here - see this block's own top comment.
                            ChildLinksCopy   = Asset.m_lChildLinks;
                            NewLastWriteTime = Asset.m_LastWriteTime;
                            bShouldCascade   = true;
                        }))
                        {
                            // The asset vanished from the map while we were waiting for file access
                            // (e.g. moved to Trash concurrently) - nothing left to stamp or cascade.
                            std::wcout << L"Asset no longer in our asset list after waiting for file access: " << file_path << L"\n";
                        }

                        // Cascade to dependents AFTER the AssetDataBase write lock above has been fully
                        // released - see this block's own top comment for why.
                        if (bShouldCascade)
                        {
                            for ( auto& E : ChildLinksCopy )
                            {
                                if (false == FileMonitorChanges.m_LibraryDB.m_InfoByTypeDataBase.FindAsReadOnly(E.m_Type, [&](const std::unique_ptr<library_db::info_db>& TypeDB)
                                    {
                                        TypeDB->m_InfoDataBase.FindAsWrite(E.m_Instance, [&](library_db::info_node& InfoNode)
                                            {
                                                InfoNode.m_NewestDependencyTime = std::max(InfoNode.m_NewestDependencyTime, NewLastWriteTime);
                                                FileMonitorChanges.m_LibraryDB.AddToCompilationQueueIfNeeded(*TypeDB, InfoNode);
                                            });
                                    }))
                                {
                                    std::wcout << L"Unable to find one of the resource references for: " << file_path << L"\n";
                                }
                            }
                        }
                    }

                    //
                    // Get the next entry
                    //
                    if ( notify_info->NextEntryOffset == 0 ) 
                    {
                        notify_info = nullptr;
                    }
                    else
                    {
                        // Get the next notification (if any)
                        notify_info = reinterpret_cast<FILE_NOTIFY_INFORMATION*>
                        (
                            reinterpret_cast<char*>(notify_info) + notify_info->NextEntryOffset
                        );
                    }
                }
            };
            std::thread Worker([&] { std::vector<char> Batch; while (Changes.Pop(Batch)) Process(Batch); });

            while( FileMonitorChanges.m_bRunning.load() )
            {
                const BOOL result = ReadDirectoryChangesW
                    ( dir_handle
                    , buffer.get()
                    , static_cast<DWORD>(buffer->size() * sizeof(*(buffer->data())))
                    , TRUE                          // Watch subdirectories
                    , FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_FILE_NAME   // a descriptor is saved by rename over the file (descriptor::base::Serialize)
                    , &bytes_returned
                    , nullptr
                    , nullptr
                    );
                
                if (!FileMonitorChanges.m_bRunning.load()) break;

                // Check for errors
                if (!result) 
                {
                    DWORD error = GetLastError();
                    if (error == ERROR_OPERATION_ABORTED) 
                    {
                        std::wcout << L"Operation canceled.\n";
                        break;
                    }
                    std::cerr << "Error: " << error << '\n';
                    break;
                }

                Changes.Push(buffer.get(), bytes_returned);
            }

            Changes.Close();
            Worker.join();

            CloseHandle(dir_handle);
        }

        static void MonitorResourceFileChangesPerPath(file_monitor_changes& FileMonitorChanges, std::wstring_view GivenPath )
        {
            const std::wstring Path = std::format(L"{}/{}", FileMonitorChanges.m_LibraryDB.m_Library.m_Path, GivenPath);

            const HANDLE dir_handle = CreateFileW
            ( Path.c_str()
            , FILE_LIST_DIRECTORY
            , FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE
            , nullptr
            , OPEN_EXISTING
            , FILE_FLAG_BACKUP_SEMANTICS
            , nullptr
            );

            if (dir_handle == INVALID_HANDLE_VALUE)
            {
                std::cerr << "Error opening directory: " << GetLastError() << '\n';
                return;
            }

            // Larger buffer for recursive monitoring
            auto buffer = std::make_unique<std::array<int64_t, 4096>>();
            DWORD bytes_returned;

            change_queue Changes;
            auto Process = [&](std::vector<char>& Batch)
            {
                FILE_NOTIFY_INFORMATION* notify_info = reinterpret_cast<FILE_NOTIFY_INFORMATION*>(Batch.data());
                while (notify_info && FileMonitorChanges.m_bRunning.load())
                {
                    if (false == IsWrite(notify_info->Action)) { notify_info = Next(notify_info); continue; }

                    constexpr static std::wstring_view  DescriptorName  = L"descriptor.txt";
                    auto                                FilePath        = std::wstring_view(notify_info->FileName, notify_info->FileNameLength / sizeof(wchar_t));
                    bool                                bSkipFile       = false;
                    xresource::full_guid                ResourceGuid    = {};

                    if (DescriptorName.size() > FilePath.size())
                    {
                        bSkipFile = true;
                    }
                    else
                    {
                        for (int i = 1; i < static_cast<int>(DescriptorName.size()); ++i)
                        {
                            if (towlower(FilePath[FilePath.size() - i]) != DescriptorName[DescriptorName.size() - i])
                            {
                                bSkipFile = true;
                            }
                        }

                        // Get the ResourceGuid...
                        if (bSkipFile==false)
                        {
                            auto pos = FilePath.find(L'\\');
                            if ( pos != std::wstring_view::npos )  
                            {
                                auto TypeName = xstrtool::To(std::wstring(std::wstring_view( FilePath.data(), pos )));
                                if ( auto E = FileMonitorChanges.m_AssetPluginsDB.m_mPluginsByTypeName.find(TypeName); E != FileMonitorChanges.m_AssetPluginsDB.m_mPluginsByTypeName.end() )
                                {
                                    auto& Plugin = FileMonitorChanges.m_AssetPluginsDB.m_lPlugins[E->second];
                                    ResourceGuid.m_Type = Plugin.m_TypeGUID;

                                    pos = FilePath.find(L'\\', pos + 1);
                                    assert(pos != std::wstring_view::npos);

                                    pos = FilePath.find(L'\\', pos + 1);
                                    assert(pos != std::wstring_view::npos);

                                    auto posEnd = FilePath.find(L'.', pos + 1);
                                    assert(posEnd != std::wstring_view::npos);

                                    auto        InstanceName = std::wstring_view(FilePath.data()+pos+1, posEnd - pos - 1);
                                    wchar_t*    end;
                                    ResourceGuid.m_Instance.m_Value = std::wcstoull(InstanceName.data(), &end, 16);

                                    //
                                    // Wait until we have access to read
                                    //
                                    const std::wstring FullPath = std::format(L"{}/{}/{}", FileMonitorChanges.m_LibraryDB.m_Library.m_Path, GivenPath, FilePath);
                                    if (false == WaitForReadAccess(FullPath))
                                    {
                                        std::wcout << L"Descriptor went away before it could be read: " << FullPath << L"\n";
                                    }
                                    // Check if we need to compile the file
                                    else if (false == FileMonitorChanges.m_LibraryDB.m_InfoByTypeDataBase.FindAsReadOnly(ResourceGuid.m_Type, [&](const std::unique_ptr<library_db::info_db>& InfoDB)
                                    {
                                        if (false == InfoDB->m_InfoDataBase.FindAsWrite(ResourceGuid.m_Instance, [&](library_db::info_node& InfoNode)
                                            {
                                                InfoNode.m_bHasDescriptor = true;
                                                InfoNode.m_DescriptorTime = std::filesystem::last_write_time(FullPath);
                                                FileMonitorChanges.m_LibraryDB.AddToCompilationQueueIfNeeded(*InfoDB, InfoNode);
                                            }))
                                        {
                                            // Could not find the instance....
                                            std::wcout << L"Unable to find one of the resource instance for : " << FilePath << L"\n";
                                        }
                                    }))
                                    {
                                        // Could not find the type...
                                        std::wcout << L"Unable to find one of the resource type for : " << FilePath << L"\n";
                                    }
                                }
                            }
                        }
                    }

                    //
                    // Get the next entry
                    //
                    if (notify_info->NextEntryOffset == 0)
                    {
                        notify_info = nullptr;
                    }
                    else
                    {
                        // Get the next notification (if any)
                        notify_info = reinterpret_cast<FILE_NOTIFY_INFORMATION*>
                        (
                            reinterpret_cast<char*>(notify_info) + notify_info->NextEntryOffset
                        );
                    }
                }
            };
            std::thread Worker([&] { std::vector<char> Batch; while (Changes.Pop(Batch)) Process(Batch); });

            while (FileMonitorChanges.m_bRunning.load())
            {
                const BOOL result = ReadDirectoryChangesW
                (dir_handle
                    , buffer.get()
                    , static_cast<DWORD>(buffer->size() * sizeof(*(buffer->data())))
                    , TRUE                          // Watch subdirectories
                    , FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_FILE_NAME   // a descriptor is saved by rename over the file (descriptor::base::Serialize)
                    , &bytes_returned
                    , nullptr
                    , nullptr
                );

                if (!FileMonitorChanges.m_bRunning.load()) break;

                // Check for errors
                if (!result)
                {
                    DWORD error = GetLastError();
                    if (error == ERROR_OPERATION_ABORTED)
                    {
                        std::wcout << L"Operation canceled.\n";
                        break;
                    }
                    std::cerr << "Error: " << error << '\n';
                    break;
                }

                Changes.Push(buffer.get(), bytes_returned);
            }

            Changes.Close();
            Worker.join();

            CloseHandle(dir_handle);
        }
    };

    //================================================================================================

    struct process_info_job final : xscheduler::job<0>
    {
        enum class state
        { IDLE
        , READY_TO_RUN
        , RUNNING
        , DONE
        };

        using err_list = xcontainer::lock::object<std::vector<std::wstring>, xcontainer::lock::spin>;

        library_mgr*                 m_pLibraryMgr   = nullptr;
        library_db*                  m_pLibraryDB    = nullptr;
        std::atomic<state>           m_State         = { state::IDLE };
        std::atomic<bool>            m_bCancel       = { false };
        err_list                     m_lErrors       = {};
        xproperty::settings::context m_Context       = {};

        //------------------------------------------------------------------------------------------

        void setup(library_mgr& LibMgr, library_db& LibraryDB, xproperty::settings::context&& Context )
        {
            m_pLibraryMgr = &LibMgr;
            m_pLibraryDB  = &LibraryDB;
            m_Context     = std::move(Context);
            m_State       = state::READY_TO_RUN;
        }

        //------------------------------------------------------------------------------------------

        process_info_job() : xscheduler::job<0>{ xscheduler::str_v<"Process_Infos">, xscheduler::job_definition::make<xscheduler::when_done::DO_NOTHING>() }
        {
        }

        //------------------------------------------------------------------------------------------

        xerr LoadInfo( const std::wstring_view LibraryPath, const std::wstring_view Path, const std::wstring_view ResourcePath, const std::wstring_view RelativePath )
        {
            // Load the file
            xresource_pipeline::info        Info                = {};
            std::filesystem::file_time_type InfoTime            = NoFileTime();
            std::filesystem::file_time_type DescriptorTime      = NoFileTime();
            std::filesystem::file_time_type ResourceTime        = NoFileTime();
            std::filesystem::file_time_type NewestDependencyTime = NoFileTime();
            std::error_code                 Ec                  = {};
            const bool                      bInfoFileExists     = std::filesystem::exists(Path, Ec) ? !Ec : false;
            const std::wstring              DescriptorPath      = std::wstring{ Path.substr(0, Path.find_last_of(L'\\') + 1) } + L"Descriptor.txt";
            const bool                      bDescriptorExists   = std::filesystem::exists(DescriptorPath, Ec) ? !Ec : false;
            const bool                      bResourceExists     = (std::filesystem::exists(ResourcePath, Ec) ? !Ec : false) && !std::filesystem::exists(compilation::UnfinishedMark(LibraryPath, RelativePath), Ec);
            const std::wstring              DependencyPath      = std::format(L"{}/Cache/Resources/Logs{}.log/dependencies.txt", LibraryPath, RelativePath);
            bool                            bDependencyExists   = bResourceExists && std::filesystem::exists(DependencyPath, Ec) ? !Ec : false;
            xresource_pipeline::dependencies Dependencies;

            if (bInfoFileExists)
            {
                if (auto Err = Info.Serialize(true, Path, m_Context); Err)
                {
                    std::lock_guard Lk(m_lErrors);
                    m_lErrors.get().push_back(std::format(L"Fail to load info file[{}] with error[{}]", Path, xstrtool::To(Err.getMessage())));
                    printf("[INFO] %ls\n", m_lErrors.get().back().c_str());
                    return Err;
                }

                InfoTime = std::filesystem::last_write_time(Path);
            }
            else
            {
                std::lock_guard Lk(m_lErrors);
                m_lErrors.get().push_back(std::format(L"Fail to find the info file[{}] with error[{}]", Path, xstrtool::To(Ec.message()) ));
                return xerr::create_f<xerr::default_states,"Fail to find Info file">();
            }

            if (bDescriptorExists) DescriptorTime = std::filesystem::last_write_time(DescriptorPath);
            if (bResourceExists)   ResourceTime   = std::filesystem::last_write_time(ResourcePath);

            if (bDependencyExists)
            {
                xproperty::settings::context Context;
                if ( auto Err = Dependencies.Serialize(true, DependencyPath, Context); Err )
                {
                    std::lock_guard Lk(m_lErrors);
                    m_lErrors.get().push_back(std::format(L"Fail to read the dependency file [{}] with error[{}]", DependencyPath, xstrtool::To(Err.getMessage())));
                    bDependencyExists = false;
                }
                else
                {
                    for ( auto& E : Dependencies.m_Assets )
                    {
                        auto& AssetPath = E;
                        m_pLibraryDB->m_AssetDataBase.FindAsWriteOrCreate(AssetPathKey(AssetPath), [&](library_db::asset& Asset)
                        {
                            Asset.m_Path            = ResolveAssetPath(LibraryPath, AssetPath);      // the file as it is on disk (AssetPathKey, ResolveAssetPath)
                            const auto FullPath = std::format(L"{}/{}", LibraryPath, Asset.m_Path);
                            // A dependency that is not there (a cleared cache that kept this resource's output but not the log it depends on, a file that was deleted) used to throw
                            // here and end the editor at startup. It means the resource has to be compiled again: it is newer than the output by definition.
                            std::error_code DependencyEc;
                            Asset.m_LastWriteTime   = std::filesystem::last_write_time(FullPath, DependencyEc);
                            if (DependencyEc) Asset.m_LastWriteTime = std::filesystem::file_time_type::clock::now();
                        }
                        , [&](library_db::asset& Asset)
                        {
                            // Every resource that depends on the file takes its time (called after the create above too). It used to be taken only by the
                            // first resource to list the file: a shader include shared by several materials (xlionrender_surfel_gi.glsl) left the others
                            // compiled against the old include for good
                            NewestDependencyTime = std::max(NewestDependencyTime, Asset.m_LastWriteTime);
                            bool bFound = false;
                            for (auto& X : Asset.m_lChildLinks)
                                if (X == Info.m_Guid)
                                {
                                    bFound = true;
                                    break;
                                }

                            if (bFound == false) Asset.m_lChildLinks.push_back(Info.m_Guid);
                        });
                    }
                }
            }

            // The links to the parents are added AFTER the insert below, not inside it: this map is read-locked for the whole callback, and
            // reading it again from in there waits forever once another thread is queued to write it (a new type being created) - a deadlock.
            // Info is moved into the node, so what the links need is copied first.
            const auto RscLinks = Info.m_RscLinks;
            const auto ChildGuid = Info.m_Guid;

            // Insert the info into the database
            m_pLibraryDB->m_InfoByTypeDataBase.FindAsReadOnlyOrCreate
            ( {Info.m_Guid.m_Type}
            , [&](std::unique_ptr<library_db::info_db>& Entry)
            {
                Entry = std::make_unique<library_db::info_db>();
            }
            ,[&](const std::unique_ptr<library_db::info_db>& Entry)
            {
                Entry->m_TypeGUID = Info.m_Guid.m_Type;
                Entry->m_InfoDataBase.FindAsWriteOrCreate
                ( Info.m_Guid.m_Instance
                , [&](library_db::info_node&)
                {
                    // No need to do anything special at creation side...
                }
                , [&](library_db::info_node& InfoNode)
                {
                    // Make sure we update the path and the info
                    InfoNode.m_Path                 = std::move(Path);
                    InfoNode.m_Info                 = std::move(Info);
                    InfoNode.m_InfoReadTime         = InfoTime;
                    InfoNode.m_InfoTime             = InfoTime;
                    InfoNode.m_DescriptorTime       = DescriptorTime;
                    InfoNode.m_ResourceTime         = ResourceTime;
                    InfoNode.m_bHasDescriptor       = bDescriptorExists;
                    InfoNode.m_bHasResource         = bResourceExists;
                    InfoNode.m_bHasDependencies     = bDependencyExists;
                    InfoNode.m_NewestDependencyTime = NewestDependencyTime;
                    // The virtual resources it lists count (library_db::m_VirtualRefs). One a reload stops listing waits for the next scan
                    (void)m_pLibraryDB->UpdateVirtualRefs(InfoNode.m_Dependencies.m_VirtualResources, Dependencies.m_VirtualResources, m_pLibraryDB->RootOwner(InfoNode.m_Info.m_Guid));
                    InfoNode.m_Dependencies         = std::move(Dependencies);
                    InfoNode.m_State                = library_db::info_node::state::IDLE;

                    //
                    // Check if we should insert this entry in the compilation queue
                    //
                    m_pLibraryDB->AddToCompilationQueueIfNeeded(*Entry, InfoNode);
                });
            });

            //
            // Insert all the child links (no lock of m_InfoByTypeDataBase is held here)
            //
            for (const auto& LinkGuid : RscLinks)
            {
                m_pLibraryDB->m_InfoByTypeDataBase.FindAsReadOnlyOrCreate
                ({ LinkGuid.m_Type }
                , [&](std::unique_ptr<library_db::info_db>& Entry)
                {
                    Entry = std::make_unique<library_db::info_db>();
                }
                , [&](const std::unique_ptr<library_db::info_db>& Entry)
                {
                    Entry->m_InfoDataBase.FindAsWriteOrCreate
                    (LinkGuid.m_Instance
                    , [&](library_db::info_node&)
                    {
                        // No need to do anything special at creation side...
                    }
                    , [&](library_db::info_node& ParentInfoNode)
                    {
                        // A resource loaded again (a virtual one, after each compile of its parent) is linked once
                        if (std::ranges::find(ParentInfoNode.m_lChildLinks, xresource::full_guid{ ChildGuid }) == ParentInfoNode.m_lChildLinks.end())
                            ParentInfoNode.m_lChildLinks.push_back({ ChildGuid });
                    });
                });
            }

            // "Which library owns this resource" (library_mgr::m_RscToLibraryMap) is populated from
            // EnsureLibraryLoaded, right after this whole scan finishes - NOT here. library_mgr's own
            // definition sits textually AFTER process_info_job in this file (it owns/constructs
            // process_info_job instances), so it's still an incomplete type at this point and
            // m_pLibraryMgr can only ever be used as an opaque pointer from inside this function.
            return {};
        }

        //------------------------------------------------------------------------------------------

        void ProcessInfos(const std::wstring_view& LibraryPath, const std::wstring_view& Path, const std::wstring_view& ResourcePath )
        {
            xscheduler::task_group TG({"Collect Infos from Path"});

            //
            // Read all the infos
            //
            const std::uint16_t ProjectPathLength = static_cast<std::uint16_t>(Path.length() );
            for (const auto& entry : std::filesystem::recursive_directory_iterator(Path))
            {
                if (m_bCancel) return;

                if (std::filesystem::is_directory(entry.path()))
                {
                    if (entry.path().extension() == L".desc")
                    {
                        struct data
                        {
                            std::wstring        m_DescriptorPath;
                            std::wstring_view   m_ResourcePath;
                            std::uint16_t       m_ProjectPathLength;
                            std::wstring_view   m_LibraryPath;
                        };

                        auto Data = std::make_unique<data>();
                        Data->m_DescriptorPath      = entry.path().wstring();
                        Data->m_ResourcePath        = ResourcePath;
                        Data->m_ProjectPathLength   = ProjectPathLength;
                        Data->m_LibraryPath         = LibraryPath;

                        TG.Submit( [this, pData = std::move(Data) ]
                        {
                            if (m_bCancel) return;

                            // Get the relative path of the resource from the descriptor
                            std::wstring_view RelativeResourcePath = pData->m_DescriptorPath;
                            RelativeResourcePath = RelativeResourcePath.substr(pData->m_ProjectPathLength, pData->m_DescriptorPath.length() - pData->m_ProjectPathLength - 5);

                            // Now we can compose the final path to the actual resource file
                            auto FileResourcePath = std::format(L"{}{}", pData->m_ResourcePath, RelativeResourcePath);

                            if (auto Err = LoadInfo(pData->m_LibraryPath, std::format(L"{}\\info.txt", pData->m_DescriptorPath), FileResourcePath, RelativeResourcePath); Err )
                            {
                                // We choose to ignore the errors...
                                Err.clear();
                            }
                        });
                    }
                }
                else
                {
                    // Files are ignore...
                }
            }
        }

        //------------------------------------------------------------------------------------------

        void OnDone() noexcept override
        {
            m_State = state::DONE;
        }

        //------------------------------------------------------------------------------------------

        void OnRun() noexcept override
        {
            m_State = state::RUNNING;

            if ( m_bCancel == false ) ProcessInfos(m_pLibraryDB->m_Library.m_Path, m_pLibraryDB->m_Library.m_UserDescriptorPath, m_pLibraryDB->m_Library.m_ResourcePath);
        }
    };

    //------------------------------------------------------------------------------------------------
    //
    // Library Mgr
    //
    //------------------------------------------------------------------------------------------------
    struct library_mgr
    {
        struct process_descriptors_info
        {
            xscheduler::task_group&         m_Channel;
            library_db&                     m_Project;
            xproperty::settings::context&   m_Context;
            const bool                      m_isUser;
        };

        //------------------------------------------------------------------------------------------------

        xerr CreatePath( const std::wstring_view Path) const noexcept
        {
            std::error_code         ec;
            std::wstring            Normalized{ Path };
#ifndef _WIN32
            // the paths of the editor are built with '\' (Windows): std::filesystem on Linux takes that for a part of a name and cannot make the folders in between
            std::replace(Normalized.begin(), Normalized.end(), L'\\', L'/');
#endif
            std::filesystem::path   path{ Normalized };

            std::filesystem::create_directories(path, ec);
            if (ec)
            {
                printf("Fail to create a directory [%s] with error [%s]\n", xstrtool::To(Path).c_str(), ec.message().c_str()); std::fflush(stdout);
                return xerr::create_f<xerr::default_states, "Fail to create a directory">();
            }

            return {};
        }

        //------------------------------------------------------------------------------------------------

        xresource_editor::folder::guid getValidParentFolder(const library::guid glibraryGUID, const xresource::full_guid& gDescriptor) noexcept
        {
            xresource_editor::folder::guid   ParentFolder    = {};

            getInfo(glibraryGUID, gDescriptor, [&](xresource_pipeline::info& Info )
            {
                for ( auto& E : Info.m_RscLinks )
                {
                    if ( E.m_Type == xresource_editor::folder::type_guid_v && E != xresource_editor::folder::trash_guid_v )
                    {
                        // Make sure that the parent is not erased...
                        getInfo(glibraryGUID, E, [&](xresource_pipeline::info& Info)
                        {
                            if (Info.m_RscLinks.empty() || Info.m_RscLinks[0] != xresource_editor::folder::trash_guid_v)
                                ParentFolder.m_Instance = Info.m_Guid.m_Instance;
                        });
                        break;
                    }
                }
            });
            return ParentFolder;
        }

        //------------------------------------------------------------------------------------------

        // Multi-key InfoData nesting order: Trash(W) -> per-child Child(W, FindForDelete) -> per-
        // RscLink Parent-of-child(W). UI-thread-only - see library_db's own top comment for why a
        // fixed order isn't required across functions, only that this one stays internally consistent.
        template<typename T_CALLBACK = decltype([](int,int){}) >
        std::string EmptyTrashcan(const library::guid glibraryGUID, T_CALLBACK&& Callback = T_CALLBACK{} )
        {
            std::string Error;

            bool foundLibrary = m_mLibraryDB.FindAsReadOnly(glibraryGUID, [&](const std::unique_ptr<library_db>& Library)
            {
                bool bFoundFolderType = Library->m_InfoByTypeDataBase.FindAsReadOnly(xresource_editor::folder::trash_guid_v.m_Type, [&](const std::unique_ptr<library_db::info_db>& FolderInfoDB)
                {
                    bool bTrashInstanceFound = FolderInfoDB->m_InfoDataBase.FindAsWrite(xresource_editor::folder::trash_guid_v.m_Instance, [&](library_db::info_node& TrashNode)
                    {
                        const int  OriginalCount   = static_cast<int>(TrashNode.m_lChildLinks.size());
                        int        Index           = 0;
                        for ( auto& ItemToDelete : TrashNode.m_lChildLinks )
                        {
                            // Let the User know what is going on...
                            Callback( Index++, OriginalCount );

                            assert(ItemToDelete != xresource_editor::folder::trash_guid_v);

                            //
                            // Handle specific child
                            //
                            bool bFoundChildType = Library->m_InfoByTypeDataBase.FindAsReadOnly(ItemToDelete.m_Type, [&](const std::unique_ptr<library_db::info_db>& ChildTypeInfoDB)
                            {
                                // Get the child instance
                                bool bChildFound = ChildTypeInfoDB->m_InfoDataBase.FindForDelete(ItemToDelete.m_Instance, [&](library_db::info_node& ChildInfoNode)
                                {
                                    //
                                    // Remove itself from any parents
                                    //
                                    assert(ChildInfoNode.m_Info.m_RscLinks[0] == xresource_editor::folder::trash_guid_v);
                                    for ( auto& ItemParent : ChildInfoNode.m_Info.m_RscLinks )
                                    {
                                        if (ItemParent == xresource_editor::folder::trash_guid_v) continue;

                                        //
                                        // Detach from parent
                                        //
                                        bool bFoundParentType = Library->m_InfoByTypeDataBase.FindAsReadOnly(ItemParent.m_Type, [&](const std::unique_ptr<library_db::info_db>& ParentTypeInfoDB)
                                        {
                                            // Get the child instance
                                            bool bParentFound = ParentTypeInfoDB->m_InfoDataBase.FindAsWrite(ItemParent.m_Instance, [&](library_db::info_node& ParentInfoNode)
                                            {
                                                for ( auto& ChildRef : ParentInfoNode.m_lChildLinks)
                                                {
                                                    if (ChildRef == ItemToDelete)
                                                    {
                                                        ParentInfoNode.m_lChildLinks.erase(ParentInfoNode.m_lChildLinks.begin() + static_cast<int>(&ChildRef - ParentInfoNode.m_lChildLinks.data()));
                                                        // Should only be there ones...
                                                        return;
                                                    }
                                                }

                                                // We were not able to find our child in the parent references... something very bad happen...
                                                assert(false);
                                            });
                                        });
                                    }

                                    //
                                    // Remove all its dependencies
                                    //
                                    {
                                        for (auto& E : ChildInfoNode.m_Dependencies.m_Assets)
                                        {
                                            bool bEraseTheEntireThing = false;
                                            const auto WE = AssetPathKey(E);

                                            Library->m_AssetDataBase.FindAsWrite( WE, [&](library_db::asset& Asset )
                                            {
                                                for( auto& G : Asset.m_lChildLinks )
                                                {
                                                    if ( G == ChildInfoNode.m_Info.m_Guid )
                                                    {
                                                        Asset.m_lChildLinks.erase(Asset.m_lChildLinks.begin() + static_cast<int>(&G - Asset.m_lChildLinks.data()));
                                                    }
                                                }

                                                if(Asset.m_lChildLinks.empty()) bEraseTheEntireThing = true;
                                            });

                                            if (bEraseTheEntireThing)
                                            {
                                                Library->m_AssetDataBase.FindForDelete( WE, [](library_db::asset&){});
                                            }
                                        }
                                    }

                                    //
                                    // OK Now we should be able to delete the disk space from our entry
                                    //
                                    std::error_code ec;
                                    std::wstring    FolderPath = ChildInfoNode.m_Path.substr(0, ChildInfoNode.m_Path.find_last_of(L"\\"));
                                    if (std::filesystem::exists(FolderPath))
                                    {
                                        std::uintmax_t removedCount = std::filesystem::remove_all(FolderPath, ec);
                                        if (ec)
                                        {
                                            Error = std::format("Error removing {} path with error code: {}", xstrtool::To(FolderPath), ec.message());
                                            printf("Error: %s \n", Error.c_str());
                                            Error.clear();
                                        }
                                        else
                                        {
                                            // Clean up a bit... check if the paths are empty and if so remove the directories
                                            for (int i = 0; i < 2; ++i)
                                            {
                                                FolderPath = FolderPath.substr(0, FolderPath.find_last_of(L"\\"));
                                                if (auto Result = has_content(FolderPath); std::holds_alternative<bool>(Result))
                                                {
                                                    if (std::get<bool>(Result) == false)
                                                    {
                                                        std::filesystem::remove_all(FolderPath, ec);
                                                        if (ec)
                                                        {
                                                            Error = std::format("Error removing {} path with error code: {}", xstrtool::To(FolderPath), ec.message());
                                                            printf("Error: %s \n", Error.c_str());
                                                            Error.clear();
                                                            break;
                                                        }
                                                    }
                                                    else
                                                    {
                                                        break;
                                                    }
                                                }
                                                else
                                                {
                                                    printf("Error: %s \n", std::get<std::string>(Result).c_str());
                                                    break;
                                                }
                                            }
                                        }
                                    }
                                });

                                if (bChildFound == false)
                                {
                                    Error = "Unable to find the instance of the resource that we are trying to delete for the given Library";
                                }
                            });

                            if (bFoundChildType == false)
                            {
                                Error = "Unable to find one of the resource types that we are trying to delete for the given Library";
                            }
                        }

                        //
                        // OK So we have deleted all the entries at this point
                        //
                        TrashNode.m_lChildLinks.clear();
                    });

                    if (bTrashInstanceFound == false)
                    {
                        Error = "Unable to find the Transcan for the given Library";
                    }
                });

                if (bFoundFolderType == false)
                {
                    Error = "Unable to find the folder type for the given Library";
                }
            });
            if (foundLibrary==false)
            {
                Error = "Library not found";
            }

            return Error;
        }

        //------------------------------------------------------------------------------------------------
        // The virtual resources of an owner (all the chain) that nothing lists: the ones its compiler no longer makes (a material gone from the model, an import
        // turned off, a font mode changed). They stay on disk with their edits; this is what "Remove unused imported resources" takes away. Shallowest first.
        std::vector<xresource::full_guid> UnusedVirtualsOf(const library::guid LibraryGUID, const xresource::full_guid Owner) noexcept
        {
            const auto All = VirtualDescendantsOf(LibraryGUID, Owner);
            std::vector<xresource::full_guid> Unused;
            m_mLibraryDB.FindAsReadOnly(LibraryGUID, [&](const std::unique_ptr<library_db>& Library)
            {
                for (auto& G : All) if (!Library->m_Chain.IsListed(G)) Unused.push_back(G);
            });
            return Unused;
        }

        // Every resource that has the owner as its parent, and theirs in turn (the virtual resources of an owner, used or not), parents first
        std::vector<xresource::full_guid> VirtualDescendantsOf(const library::guid LibraryGUID, const xresource::full_guid Owner) noexcept
        {
            std::vector<xresource::full_guid> All, Frontier{ Owner };
            while (!Frontier.empty())
            {
                const auto Guid = Frontier.back();
                Frontier.pop_back();
                std::vector<xresource::full_guid> Children;
                getNodeInfo(LibraryGUID, Guid, [&](library_db::info_node& Node) { Children = Node.m_lChildLinks; });
                for (auto& C : Children)
                    if (std::ranges::find(All, C) == All.end()) { All.push_back(C); Frontier.push_back(C); }
            }
            return All;
        }

        // Loads the descriptor folder of a virtual resource (its Info.txt is there) into the library, as the scan does: a restored one (an undo)
        void LoadVirtualDescriptor(const library::guid LibraryGUID, const xresource::full_guid Guid) noexcept
        {
            auto pPlugin = m_AssetPluginsDB.find(Guid.m_Type);
            if (!pPlugin) return;
            const auto Value    = Guid.m_Instance.m_Value;
            const auto Relative = std::format(L"\\{}\\{:02X}\\{:02X}\\{:X}", xstrtool::To(pPlugin->m_TypeName), Value & 0xFF, (Value >> 8) & 0xFF, Value);
            m_mLibraryDB.FindAsReadOnly(LibraryGUID, [&](const std::unique_ptr<library_db>& Library)
            {
                process_info_job Job;
                Job.setup(*this, *Library, xproperty::settings::context{});
                if (auto Err = Job.LoadInfo(Library->m_Library.m_Path, std::format(L"{}{}.desc\\info.txt", Library->m_Library.m_UserDescriptorPath, Relative)
                    , std::format(L"{}{}", Library->m_Library.m_ResourcePath, Relative), Relative); Err) Err.clear();
            });
        }

        // Whether it is a virtual resource (made by another resource's compiler: no picker offers it, only its owner assigns it)
        bool IsVirtualResource(const xresource::full_guid Guid) noexcept
        {
            bool bVirtual = false;
            getNodeInfo(Guid, [&](library_db::info_node& Node) { bVirtual = library_db::IsVirtual(Node); });
            return bVirtual;
        }

        // The resource ended its compile (or never began it): its virtual resources, and the ones after it in the chain, may queue
        void ReleaseBusy(const library::guid LibraryGUID, const xresource::full_guid Guid) noexcept
        {
            m_mLibraryDB.FindAsReadOnly(LibraryGUID, [&](const std::unique_ptr<library_db>& Library) { Library->ReleaseBusy(Guid); });
        }

        //------------------------------------------------------------------------------------------------
        // Who may use a virtual resource: only the resources with the same owner (the owner itself, or another of its virtual resources: an
        // Anim Package uses its Skeleton, a Material Instance its Textures). Looks at the dependencies a compile just wrote (the resources
        // it uses) and returns what is wrong with them: empty when every virtual resource in there is the owner's own.
        std::string CheckVirtualDependencies(const library::guid LibraryGUID, const xresource::full_guid Node, const std::wstring& DependencyPath) const noexcept
        {
            xresource_pipeline::dependencies Dependencies;
            {
                xproperty::settings::context Context;
                if (std::error_code Ec; !std::filesystem::exists(DependencyPath, Ec) || Ec) return {};
                if (auto Err = Dependencies.Serialize(true, DependencyPath, Context); Err) return {};
            }

            struct wrong { xresource::full_guid m_Used; xresource::full_guid m_Owner; xresource::full_guid m_NodeOwner; };
            std::vector<wrong> Wrong;
            m_mLibraryDB.FindAsReadOnly(LibraryGUID, [&](const std::unique_ptr<library_db>& Library)
            {
                const auto NodeOwner = Library->RootOwner(Node);
                for (auto& Used : Dependencies.m_Resources)
                {
                    const auto UsedOwner = Library->RootOwner(Used);
                    if (UsedOwner != Used && UsedOwner != NodeOwner) Wrong.push_back({ Used, UsedOwner, NodeOwner });
                }
            });

            std::string Message;
            for (auto& W : Wrong)
                Message += std::format("[Error] this resource uses the virtual resource [{}] that belongs to [{}]. A virtual resource can only be used by its owner and by the other virtual resources of its owner (use \"Duplicate as override\" to get a real copy)\n"
                                      , GetResourceVirtualPath(LibraryGUID, W.m_Used), GetResourceVirtualPath(LibraryGUID, W.m_Owner));
            return Message;
        }

        //------------------------------------------------------------------------------------------------

        // Takes a virtual resource away: it leaves the library and the disk - its descriptor folder, its compiled data and its log - and the
        // virtual resources it listed count one less (they go too when that was the last). Nothing calls it on its own: a virtual resource nothing
        // lists any more stays with its edits (library_db::IsBlockedVirtual); the command that removes the unused ones of an owner calls this.
        // Only a virtual resource goes: a real resource is never deleted this way. Nesting: Entry(FindForDelete) -> per-RscLink Parent(W),
        // EmptyTrashcan's own per-child order.
        void RemoveVirtualResource(const library::guid LibraryGUID, const xresource::full_guid Guid) noexcept
        {
            std::wstring                      DescriptorFolder;
            std::vector<xresource::full_guid> Dropped;
            m_mLibraryDB.FindAsReadOnly(LibraryGUID, [&](const std::unique_ptr<library_db>& Library)
            {
                Library->m_InfoByTypeDataBase.FindAsReadOnly(Guid.m_Type, [&](const std::unique_ptr<library_db::info_db>& TypeDB)
                {
                    // Look first: FindForDelete would remove an entry this must keep
                    bool bVirtual = false;
                    TypeDB->m_InfoDataBase.FindAsReadOnly(Guid.m_Instance, [&](const library_db::info_node& Node)
                    {
                        bVirtual = library_db::IsVirtual(Node);
                    });
                    if (!bVirtual) return;

                    TypeDB->m_InfoDataBase.FindForDelete(Guid.m_Instance, [&](library_db::info_node& Node)
                    {
                        for (auto& Parent : Node.m_Info.m_RscLinks)
                        {
                            Library->m_InfoByTypeDataBase.FindAsReadOnly(Parent.m_Type, [&](const std::unique_ptr<library_db::info_db>& ParentDB)
                            {
                                ParentDB->m_InfoDataBase.FindAsWrite(Parent.m_Instance, [&](library_db::info_node& ParentNode)
                                {
                                    std::erase(ParentNode.m_lChildLinks, Guid);
                                });
                            });
                        }

                        for (auto& E : Node.m_Dependencies.m_Assets)
                        {
                            bool bUnused = false;
                            Library->m_AssetDataBase.FindAsWrite(AssetPathKey(E), [&](library_db::asset& Asset)
                            {
                                std::erase(Asset.m_lChildLinks, Node.m_Info.m_Guid);
                                bUnused = Asset.m_lChildLinks.empty();
                            });
                            if (bUnused) Library->m_AssetDataBase.FindForDelete(AssetPathKey(E), [](library_db::asset&) {});
                        }

                        DescriptorFolder = Node.m_Path.substr(0, Node.m_Path.find_last_of(L'\\'));
                        Dropped          = Library->UpdateVirtualRefs(Node.m_Dependencies.m_VirtualResources, {}, {});
                        m_ModificationCounter++;
                    });
                });
            });
            if (DescriptorFolder.empty()) return;

            std::string TypeName;
            if (auto P = m_AssetPluginsDB.find(Guid.m_Type); P) TypeName = P->m_TypeName;
            const auto  Value = Guid.m_Instance.m_Value;
            const auto  Sub   = std::format(L"{}\\{:02X}\\{:02X}\\{:X}", xstrtool::To(TypeName), Value & 0xFF, (Value >> 8) & 0xFF, Value);

            std::error_code Ec;
            std::filesystem::remove_all(DescriptorFolder, Ec);
            if (!TypeName.empty())
            {
                std::filesystem::remove_all(std::format(L"{}\\Cache\\Resources\\Platforms\\WINDOWS\\{}", m_ProjectPath, Sub), Ec);
                std::filesystem::remove_all(std::format(L"{}\\Cache\\Resources\\Logs\\{}.log", m_ProjectPath, Sub), Ec);
            }

            for (auto& G : Dropped) RemoveVirtualResource(LibraryGUID, G);
        }

        //------------------------------------------------------------------------------------------------

        // Multi-key InfoData nesting order: Trash(W) -> Entry(W), recursing depth-first into each
        // entry's own children (Entry.Child(W) nested inside Entry, and so on) before unwinding - depth
        // matches the real folder hierarchy, not fixed. Fully unwinds before the separate, non-nested
        // MoveDescriptor(...) call below. UI-thread-only - see library_db's own top comment.
        std::string MoveFromTrashTo(const library::guid glibraryGUID, const xresource::full_guid& gDescriptor, const xresource::full_guid gNewParent ) noexcept
        {
            assert(gDescriptor != gNewParent);

            std::string             Error               = {};
            xresource::full_guid    gDescriptorParent   = {};

            bool foundLibrary = m_mLibraryDB.FindAsReadOnly(glibraryGUID, [&](const std::unique_ptr<library_db>& library)
            {
                bool bFoundFolderType = library->m_InfoByTypeDataBase.FindAsReadOnly(xresource_editor::folder::trash_guid_v.m_Type, [&](const std::unique_ptr<library_db::info_db>& FolderInfoDB)
                {
                    bool bTrashInstanceFound = FolderInfoDB->m_InfoDataBase.FindAsWrite(xresource_editor::folder::trash_guid_v.m_Instance, [&](library_db::info_node& TrashNode)
                    {
                        std::function<void(const xresource::full_guid&, bool)> ClearTrashTag = [&](const xresource::full_guid& gEntry, bool isRoot )
                        {
                            // Find the source descriptor in the library database
                            bool bFoundSourceType = library->m_InfoByTypeDataBase.FindAsReadOnly(gEntry.m_Type, [&](const std::unique_ptr<library_db::info_db>& sourceInfoDB)
                            {
                                bool bSourceIntanceFound = sourceInfoDB->m_InfoDataBase.FindAsWrite(gEntry.m_Instance, [&](library_db::info_node& sourceNode)
                                {
                                    //
                                    // Remove Trans Tag
                                    //
                                    assert(sourceNode.m_Info.m_RscLinks[0] == xresource_editor::folder::trash_guid_v);

                                    // Removed tag
                                    sourceNode.m_Info.m_RscLinks.erase(sourceNode.m_Info.m_RscLinks.begin());

                                    if (isRoot)
                                    {
                                        for ( auto& E : sourceNode.m_Info.m_RscLinks )
                                        {
                                            assert(E != xresource_editor::folder::trash_guid_v);
                                            if ( E.m_Type == xresource_editor::folder::type_guid_v)
                                            {
                                                gDescriptorParent = E;
                                                break;
                                            }
                                        }
                                    }

                                    //
                                    // Remove Entry reference from the trash
                                    //
                                    bool bFound = false;
                                    for (auto& E : TrashNode.m_lChildLinks)
                                    {
                                        if (E == gEntry)
                                        {
                                            bFound = true;
                                            TrashNode.m_lChildLinks.erase(TrashNode.m_lChildLinks.begin() + static_cast<int>( &E - &TrashNode.m_lChildLinks[0] ) );
                                            break;
                                        }
                                    }
                                    assert(bFound);

                                    // Mark this node as it has officially changed
                                    sourceNode.m_InfoChangeCount += 1;
                                    m_ModificationCounter++;

                                    //
                                    // If the entry happens to be a folder the children should come out from the trash as well
                                    //
                                    for ( auto& E : sourceNode.m_lChildLinks)
                                    {
                                        if (Error.empty()) ClearTrashTag(E, false);
                                    }
                                });
                                if (bSourceIntanceFound == false)
                                {
                                    Error = "The resource instance was not found in the database";
                                }
                            });
                            if (bFoundSourceType == false)
                            {
                                Error = "The resource instance type was not found in the library database";
                            }
                        };

                        // Move the item to the trash as well as all its children
                        ClearTrashTag(gDescriptor, true);
                    });
                    if (bTrashInstanceFound == false)
                    {
                        Error = "The trash instance was not found in the database";
                    }
                });
                if (bFoundFolderType == false)
                {
                    Error = "The folder type was not found in the library database";
                }
            });
            if (foundLibrary == false)
            {
                Error = "The library was not found in the library database";
            }

            if (Error.empty() == false ) return Error;

            //
            // Move to the new folder
            //
            if ( auto Err = MoveDescriptor(glibraryGUID, gDescriptor, gDescriptorParent, gNewParent); Err )
            {
                Err.clear();
            }

            return Error;
        }

        //------------------------------------------------------------------------------------------------

        // Multi-key InfoData nesting order: Trash(W) -> Item(W), recursing depth-first into each
        // item's own children (Item.Child(W) nested inside Item, and so on) before unwinding - depth
        // matches the real folder hierarchy, not fixed. UI-thread-only - see library_db's own top comment.
        std::string MoveToTrash(const library::guid glibraryGUID, const xresource::full_guid& gDescriptor) noexcept
        {
            std::string  Error;

            bool foundLibrary = m_mLibraryDB.FindAsReadOnly(glibraryGUID, [&](const std::unique_ptr<library_db>& library)
            {
                bool bFoundFolderType = library->m_InfoByTypeDataBase.FindAsReadOnly(xresource_editor::folder::trash_guid_v.m_Type, [&](const std::unique_ptr<library_db::info_db>& FolderInfoDB)
                {
                    bool bTrashInstanceFound = FolderInfoDB->m_InfoDataBase.FindAsWrite(xresource_editor::folder::trash_guid_v.m_Instance, [&](library_db::info_node& TrashNode)
                    {
                        std::function<void(const xresource::full_guid&)> MoveItemAnsChildrenToTrash = [&](const xresource::full_guid& gDescriptor )
                        {
                            // Find the source descriptor in the library database
                            bool bFoundSourceType = library->m_InfoByTypeDataBase.FindAsReadOnly(gDescriptor.m_Type, [&](const std::unique_ptr<library_db::info_db>& sourceInfoDB)
                            {
                                bool bSourceIntanceFound = sourceInfoDB->m_InfoDataBase.FindAsWrite(gDescriptor.m_Instance, [&](library_db::info_node& sourceNode)
                                {
                                    //
                                    // Double check that is not already in the trash
                                    //
                                    {
                                        int Index = 0;
                                        for (auto& E : sourceNode.m_Info.m_RscLinks)
                                        {
                                            if (E == xresource_editor::folder::trash_guid_v)
                                            {
                                                if (Index != 0)
                                                {
                                                    // Make sure that we move the trash folder to the front of the list
                                                    std::rotate(sourceNode.m_Info.m_RscLinks.begin(), sourceNode.m_Info.m_RscLinks.begin() + Index, sourceNode.m_Info.m_RscLinks.begin() + Index + 1);
                                                }

                                                // Already in the trash
                                                Error = "The descriptor is already in the trash";
                                                return;
                                            }
                                            Index++;
                                        }
                                    }

                                    //
                                    // OK Time to move the resource to the trash (We do this just to make sure we can restore it if we have to)
                                    // Note that we don't remove it from the existing folder... This allows us to restore it back to the original
                                    // folder if it still there as an option
                                    //
                                    sourceNode.m_Info.m_RscLinks.insert(sourceNode.m_Info.m_RscLinks.begin(), xresource_editor::folder::trash_guid_v);

                                    // Mark this node as it has officially changed
                                    sourceNode.m_InfoChangeCount += 1;
                                    m_ModificationCounter++;

                                    // Move all their children to the trash as well...
                                    for ( auto& E : sourceNode.m_lChildLinks)
                                    {
                                        MoveItemAnsChildrenToTrash(E);
                                    }

                                    //
                                    // Added as part of the trash links
                                    //
                                    TrashNode.m_lChildLinks.push_back(gDescriptor);
                                });
                                if (bSourceIntanceFound == false)
                                {
                                    Error = "The resource instance was not found in the database";
                                }
                            });
                            if (bFoundSourceType == false)
                            {
                                Error = "The resource instance type was not found in the library database";
                            }
                        };

                        // Move the item to the trash as well as all its children
                        MoveItemAnsChildrenToTrash(gDescriptor);

                    });
                    if (bTrashInstanceFound == false)
                    {
                        Error = "The trash instance was not found in the database";
                    }
                });
                if (bFoundFolderType == false)
                {
                    Error = "The folder type was not found in the library database";
                }
            });
            if (foundLibrary == false)
            {
                Error = "The library was not found in the library database";
            }

            return Error;
        }

        //------------------------------------------------------------------------------------------------
        /*
        std::string DeleteDescriptor(const library::guid glibraryGUID, const xresource::full_guid& gDescriptor) noexcept
        {
            std::string Error;
            bool foundLibrary = m_mLibraryDB.FindAsReadOnly(glibraryGUID, [&](const library_db& library)
            {
                // Find the source descriptor in the library database
                bool bFoundSourceType = library.m_InfoByTypeDataBase.FindAsReadOnly(gDescriptor.m_Type, [&](const std::unique_ptr<library_db::info_db>& sourceInfoDB)
                {
                    bool bSourceIntanceFound = sourceInfoDB->m_InfoDataBase.FindForDelete(gDescriptor.m_Instance, [&](library_db::info_node& sourceNode)
                    {
                        //
                        // OK Time to move the directory to the trash (We do this just to make sure we can restore it if we have to)
                        //
                        std::wstring    OriginalFolder = remove_substring(get_directory_path(sourceNode.m_Path), m_ProjectPath);
                        std::wstring    Destination    = std::format(L"{}\\Cache\\Temp\\Trash{}", m_ProjectPath, get_directory_path(OriginalFolder));
                        std::wstring    Source         = get_directory_path(sourceNode.m_Path);

                        Error = create_directory_path(Destination);
                        if (Error.empty() == false)
                            return;

                        Error = move_directory(std::format( L"{}\\{}", Destination, get_filename(Source) ), Source);
                        if (Error.empty() == false)
                            return;

                        // Clean up a bit... check if the paths are empty and if so remove the directories
                        for (int i=0; i<2; ++i)
                        {
                            Source = get_directory_path(Source);
                            if (auto Result = has_content(Source); std::holds_alternative<bool>(Result) )
                            {
                                if (std::get<bool>(Result) == false)
                                {
                                    std::error_code ec;
                                    std::filesystem::remove_all(Source, ec);
                                    if (ec)
                                    {
                                        Error = std::format("Error removing the source directory: {}", ec.message());
                                        printf("Error: %s \n", Error.c_str());
                                        Error.clear();
                                        break;
                                    }
                                }
                                else
                                {
                                    break;
                                }
                            }
                            else
                            {
                                printf("Error: %s \n", std::get<std::string>(Result).c_str() );
                                break;
                            }
                        }
                        
                        //
                        // Mark as things have changed
                        //
                        m_ModificationCounter += 1;

                        //
                        // Remove all the links from the source descriptor
                        //
                        for( auto& L : sourceNode.m_Info.m_RscLinks )
                        {
                            bool bFoundSourceType = library.m_InfoByTypeDataBase.FindAsReadOnly(L.m_Type, [&](const std::unique_ptr<library_db::info_db>& LinkInfoDB)
                            {
                                bool bSourceIntanceFound = LinkInfoDB->m_InfoDataBase.FindAsWrite(L.m_Instance, [&](library_db::info_node& LinkNode)
                                {
                                    // Delete the m_Info.m_Guid from the LinkNode.m_lChildLinks, should only be one
                                    bool bFound = false;
                                    LinkNode.m_lChildLinks.erase( std::remove_if(LinkNode.m_lChildLinks.begin(), LinkNode.m_lChildLinks.end(),[&](const xresource::full_guid& G)
                                    {
                                        if (G == sourceNode.m_Info.m_Guid)
                                        {
                                            bFound = true;
                                            return true;
                                        }
                                        return false;
                                    }), LinkNode.m_lChildLinks.end());

                                    assert(bFound);
                                });
                                assert(bSourceIntanceFound);
                            });
                            assert(bFoundSourceType);
                        }

                        //
                        // Remove the source descriptor from the database
                        //
                        for ( auto& D : sourceNode.m_lAssetDependencies )
                        {
                            // TODO: Delete all the dependencies
                        }
                    });
                    if (bSourceIntanceFound == false)
                    {
                        Error = "The source intance was not found in the database";
                    }
                });
                if (bFoundSourceType == false)
                {
                    Error = "The source type was not found in the library database";
                }
            });
            if (foundLibrary == false)
            {
                Error = "The library was not found in the library database";
            }
            return Error;
        }
        */

        //------------------------------------------------------------------------------------------------

        xerr RenameDescriptor(const library::guid glibraryGUID, const xresource::full_guid& gDescriptor, std::string_view NewName, bool bNewChange = true )
        {
            xerr Error;

            bool foundLibrary = m_mLibraryDB.FindAsReadOnly(glibraryGUID, [&](const std::unique_ptr<library_db>& library)
            {
                // Find the source descriptor in the library database
                bool bFoundSourceType = library->m_InfoByTypeDataBase.FindAsReadOnly(gDescriptor.m_Type, [&](const std::unique_ptr<library_db::info_db>& sourceInfoDB)
                {
                    bool bSourceIntanceFound = sourceInfoDB->m_InfoDataBase.FindAsWrite(gDescriptor.m_Instance, [&](library_db::info_node& sourceNode)
                    {
                        sourceNode.m_Info.m_Name = NewName;

                        int Count = bNewChange ? 1 : -1;
                        sourceNode.m_InfoChangeCount += Count;
                        m_ModificationCounter += Count;
                    });
                    if (bSourceIntanceFound == false)
                    {
                        Error = xerr::create_f<xerr::default_states, "The source instance was not found in the database">();
                    }
                });
                if (bFoundSourceType == false)
                {
                    Error = xerr::create_f<xerr::default_states, "The source type was not found in the library database" >();
                }
            });
            if (foundLibrary == false)
            {
                Error = xerr::create_f<xerr::default_states, "The library was not found in the library database" >();
            }

            return Error;
        }

        //------------------------------------------------------------------------------------------------

        std::string MakeDescriptorDirty(const library::guid glibraryGUID, const xresource::full_guid& gDescriptor, bool bNewChange = true )
        {
            std::string Error;

            bool foundLibrary = m_mLibraryDB.FindAsReadOnly(glibraryGUID, [&](const std::unique_ptr<library_db>& library)
            {
                // Find the source descriptor in the library database
                bool bFoundSourceType = library->m_InfoByTypeDataBase.FindAsReadOnly(gDescriptor.m_Type, [&](const std::unique_ptr<library_db::info_db>& sourceInfoDB)
                {
                    bool bSourceIntanceFound = sourceInfoDB->m_InfoDataBase.FindAsWrite(gDescriptor.m_Instance, [&](library_db::info_node& sourceNode)
                    {
                        int Count = bNewChange ? 1 : -1;
                        sourceNode.m_InfoChangeCount += Count;
                        m_ModificationCounter += Count;
                    });
                    if (bSourceIntanceFound == false)
                    {
                        Error = "The source instance was not found in the database";
                    }
                });
                if (bFoundSourceType == false)
                {
                    Error = "The source type was not found in the library database";
                }
            });
            if (foundLibrary == false)
            {
                Error = "The library was not found in the library database";
            }

            return Error;
        }

        //------------------------------------------------------------------------------------------------

        // Multi-key InfoData nesting order: Source(W) -> Target(W) -> Parent-of-source(W), a fixed
        // 3-level nest (does NOT match EmptyTrashcan's or MoveToTrash's own order - that's fine, see
        // library_db's own top comment for why). UI-thread-only.
        xerr MoveDescriptor(const library::guid& libraryGUID, const xresource::full_guid& sourceDescriptor, const xresource::full_guid& sourceParent, const xresource::full_guid& Target, bool bNewChange = true)
        {
            xerr Error = {};

            assert(libraryGUID.m_Type == xresource_editor::project::type_guid_v || libraryGUID.m_Type == xresource_editor::library::type_guid_v );
            assert(sourceDescriptor.empty()==false);
            assert(sourceParent.empty() == false);
            assert(Target.empty() == false);
            assert(libraryGUID.empty() == false);
            assert(sourceDescriptor != Target);
            assert(sourceDescriptor != sourceParent);
 //           assert(sourceParent != Target);

            bool foundLibrary = m_mLibraryDB.FindAsReadOnly(libraryGUID, [&](const std::unique_ptr<library_db>& library)
            {
                // Find the source descriptor in the library database
                bool bFoundSourceType = library->m_InfoByTypeDataBase.FindAsReadOnly(sourceDescriptor.m_Type, [&](const std::unique_ptr<library_db::info_db>& sourceInfoDB) 
                {
                    bool bSourceIntanceFound = sourceInfoDB->m_InfoDataBase.FindAsWrite(sourceDescriptor.m_Instance, [&](library_db::info_node& sourceNode) 
                    {
                        // Remove the current parent
                        int IndexToRemove = -1;
                        for( int i=0; i< sourceNode.m_Info.m_RscLinks.size(); ++i )
                        {
                            if (sourceNode.m_Info.m_RscLinks[i] == sourceParent)
                            {
                                IndexToRemove = i;
                                break;
                            }
                        }

                        if (IndexToRemove ==  -1 )
                        {
                            Error = xerr::create_f<xerr::default_states, "The source parent was not found in the source descriptor">();
                            return;
                        }

                        bool bTargetType = library->m_InfoByTypeDataBase.FindAsReadOnly(Target.m_Type, [&](const std::unique_ptr<library_db::info_db>& targetInfoDB)
                        {
                            bool bTargetInstance = targetInfoDB->m_InfoDataBase.FindAsWrite(Target.m_Instance, [&](library_db::info_node& targetNode)
                            {
                                bool bParentType = library->m_InfoByTypeDataBase.FindAsReadOnly(sourceParent.m_Type, [&](const std::unique_ptr<library_db::info_db>& parentInfoDB)
                                {
                                    // Find the target parent in the library database
                                    bool bFoundParent = parentInfoDB->m_InfoDataBase.FindAsWrite(sourceParent.m_Instance, [&](library_db::info_node& parentNode)
                                    {
                                        int ChildIndexToRemove = -1;
                                        for( int i=0; i<parentNode.m_lChildLinks.size(); ++i)
                                        {
                                            if (parentNode.m_lChildLinks[i] == sourceDescriptor)
                                            {
                                                ChildIndexToRemove = i;
                                                break;
                                            }
                                        }

                                        if (ChildIndexToRemove == -1)
                                        {
                                            Error = xerr::create_f<xerr::default_states, "The source descriptor was not found in the parent">();
                                            return;
                                        }

                                        //
                                        // Finally we can do our atomic operation...
                                        //

                                        // Remove the child link from the parent
                                        parentNode.m_lChildLinks.erase(parentNode.m_lChildLinks.begin() + ChildIndexToRemove);

                                        // Update the child links of the target parent to include the source descriptor
                                        targetNode.m_lChildLinks.push_back(sourceDescriptor);

                                        // Add the new parent... (Let's hope that we can find the parent...)
                                        sourceNode.m_Info.m_RscLinks.erase(sourceNode.m_Info.m_RscLinks.begin() + IndexToRemove);
                                        sourceNode.m_Info.m_RscLinks.push_back(Target);

                                        int Count = bNewChange ? 1 : -1;
                                        sourceNode.m_InfoChangeCount += Count;
                                        m_ModificationCounter += Count;
                                    });

                                    if (bFoundParent==false)
                                    {
                                        Error = xerr::create_f<xerr::default_states, "The parent instance was not found in the library database">();
                                        return;
                                    }
                                });

                                if (bParentType == false)
                                {
                                    Error = xerr::create_f<xerr::default_states, "The parent type was not found in the library database">();
                                    return;
                                }
                            });

                            if (bTargetInstance == false )
                            {
                                Error = xerr::create_f<xerr::default_states, "Target instance not found in the database">();
                                return;
                            }
                        });

                        if (bTargetType == false)
                        {
                            Error = xerr::create_f<xerr::default_states, "The target type was not found in the library database">();
                            return;
                        }
                    });

                    if (bSourceIntanceFound == false )
                    {
                        Error = xerr::create_f<xerr::default_states, "The source intance was not found in the database">();
                        return;
                    }
                    });

                if (bFoundSourceType == false )
                {
                    Error = xerr::create_f<xerr::default_states, "The source type was not found in the library database">();
                    return;
                }
            });

            return Error;
        }

        //------------------------------------------------------------------------------------------------

        template<typename T_CALLBACK >
        bool getInfo(const library::guid LibraryGUID, xresource::full_guid ResourceGUID, T_CALLBACK&& CallBack ) const noexcept
        {
            bool bSuccess = false;
            m_mLibraryDB.FindAsReadOnly(LibraryGUID, [&](const std::unique_ptr<library_db>& Library)
            {
                Library->m_InfoByTypeDataBase.FindAsReadOnly(ResourceGUID.m_Type, [&](const std::unique_ptr<library_db::info_db>& InfoDB)
                {
                    using Arg0          = typename details::function_traits<T_CALLBACK>::template arg<0>::type;
                    using Arg0NoRef     = std::remove_reference_t<Arg0>;

                    if constexpr (std::is_lvalue_reference_v<Arg0> && std::is_const_v<Arg0NoRef>)
                    {
                        InfoDB->m_InfoDataBase.FindAsReadOnly(ResourceGUID.m_Instance, [&](const library_db::info_node& InfoNode)
                        {
                            CallBack(InfoNode.m_Info);
                            bSuccess = true;
                        });
                    }
                    else
                    {
                        InfoDB->m_InfoDataBase.FindAsWrite(ResourceGUID.m_Instance, [&](library_db::info_node& InfoNode)
                        {
                            CallBack(InfoNode.m_Info);
                            bSuccess = true;
                        });
                    }
                });
            });
            return bSuccess;
        }

        template<typename T_CALLBACK >
        bool getNodeInfo(const xresource::full_guid& ResourceGUID, T_CALLBACK&& CallBack) noexcept
        {
            bool bSuccess = false;
            for( auto& Lib : m_mLibraryDB )
            {
                Lib.second->m_InfoByTypeDataBase.FindAsReadOnly(ResourceGUID.m_Type, [&](const std::unique_ptr<library_db::info_db>& InfoDB)
                {
                    using Arg0          = typename details::function_traits<T_CALLBACK>::template arg<0>::type;
                    using Arg0NoRef     = std::remove_reference_t<Arg0>;

                    if constexpr (std::is_lvalue_reference_v<Arg0> && std::is_const_v<Arg0NoRef>)
                    {
                        InfoDB->m_InfoDataBase.FindAsReadOnly(ResourceGUID.m_Instance, [&](const library_db::info_node& InfoNode)
                        {
                            CallBack(InfoNode);
                            bSuccess = true;
                        });
                    }
                    else
                    {
                        InfoDB->m_InfoDataBase.FindAsWrite(ResourceGUID.m_Instance, [&](library_db::info_node& InfoNode)
                        {
                            CallBack(InfoNode);
                            bSuccess = true;
                        });
                    }
                });

                if (bSuccess) break;
            }

            return bSuccess;
        }

        //------------------------------------------------------------------------------------------------

        template<typename T_CALLBACK >
        bool getNodeInfo(const library::guid LibraryGUID, xresource::full_guid ResourceGUID, T_CALLBACK&& CallBack) const noexcept
        {
            bool bSuccess = false;
            m_mLibraryDB.FindAsReadOnly(LibraryGUID, [&](const std::unique_ptr<library_db>& Library)
            {
                Library->m_InfoByTypeDataBase.FindAsReadOnly(ResourceGUID.m_Type, [&](const std::unique_ptr<library_db::info_db>& InfoDB)
                {
                    using Arg0          = typename details::function_traits<T_CALLBACK>::template arg<0>::type;
                    using Arg0NoRef     = std::remove_reference_t<Arg0>;

                    if constexpr (std::is_lvalue_reference_v<Arg0> && std::is_const_v<Arg0NoRef>)
                    {
                        InfoDB->m_InfoDataBase.FindAsReadOnly(ResourceGUID.m_Instance, [&](const library_db::info_node& InfoNode)
                        {
                            CallBack(InfoNode);
                            bSuccess = true;
                        });
                    }
                    else
                    {
                        InfoDB->m_InfoDataBase.FindAsWrite(ResourceGUID.m_Instance, [&](library_db::info_node& InfoNode)
                        {
                            CallBack(InfoNode);
                            bSuccess = true;
                        });
                    }
                });
            });
            return bSuccess;
        }

        //------------------------------------------------------------------------------------------------

        void RecompileResource(const library::guid LibraryGUID, xresource::full_guid ResourceGUID)
        {
            m_mLibraryDB.FindAsReadOnly(LibraryGUID, [&](const std::unique_ptr<library_db>& Library)
            {
                Library->m_InfoByTypeDataBase.FindAsReadOnly(ResourceGUID.m_Type, [&](const std::unique_ptr<library_db::info_db>& InfoDB)
                {
                    InfoDB->m_InfoDataBase.FindAsWrite(ResourceGUID.m_Instance, [&](library_db::info_node& InfoNode)
                    {
                        // Let us clear the descriptor time to force the issue...
                        InfoNode.m_DescriptorTime = NoFileTime();
                        InfoNode.m_ResourceTime   = NoFileTime();
                        InfoNode.m_CancelledAt    = NoFileTime();
                        // Forced: with both times cleared only a resource with a newer dependency was queued - one that failed before writing its dependencies (a
                        // failure writes none) never was, from the Recompile menu, Recompile Failed or the retry after its upstream compiled (C90)
                        Library->AddToCompilationQueueIfNeeded(*InfoDB, InfoNode, true);
                    });
                });
            });
        }

        //------------------------------------------------------------------------------------------------
        // The compilation orders. An editor that wants its resource compiled asks here and gets the log of the order (its m_Order is what
        // CancelCompile takes); asking again while the resource has an order that is not over gives that same order. Null: nothing was queued
        // (the type has no compiler, or a virtual resource that waits for its owner).

        std::shared_ptr<compilation::historical_entry::log> FindOpenOrder(const xresource::full_guid& ResourceGUID) noexcept { return m_Compilation.FindOpenOrder(ResourceGUID); }

        // The descriptor has errors, so nothing is compiled: the Compilation tab shows why, as it shows everything that went wrong with a resource - a failed order that began and
        // ended now, with the errors as its problems. The same errors are recorded once (asking again, as every click of a Feedback button does, adds nothing).
        void RecordValidationFailure(const library::guid Library, const xresource::full_guid& Guid, const std::vector<std::string>& Errors)
        {
            if (Errors.empty()) return;
            std::string Text = "[Info] The descriptor has errors: nothing was compiled\n";
            for (const auto& E : Errors) Text += "[Error] " + E + "\n";
            {
                std::scoped_lock Lk(m_Compilation.m_ValidationMutex);
                if (const auto It = m_Compilation.m_LastValidation.find(Guid.m_Instance.m_Value); It != m_Compilation.m_LastValidation.end() && It->second == Text) return;
            }
            const auto Order = m_Compilation.NewOrder(Guid, Library, false, Guid);
            auto       Log   = m_Compilation.FindOrder(Order);
            if (!Log) return;
            {
                const auto Now = std::chrono::steady_clock::now();
                xcontainer::lock::scope Lk(*Log);
                Log->get().m_Result = compilation::historical_entry::result::FAILURE;
                Log->get().m_Log    = Text;
                Log->get().m_Begin  = Log->get().m_End = Now;
            }
            { std::scoped_lock Lk(m_Compilation.m_ValidationMutex); m_Compilation.m_LastValidation[Guid.m_Instance.m_Value] = Text; }
            m_OnCompilationState.NotifyAll(*this, Library, Guid, Log);
            FinishOrder(Order, compilation::order_outcome::failed);
        }

        // Asks the Compilation tab to open the compile of this resource (its instance guid) when it is shown
        void FocusCompilation(const std::uint64_t Instance) noexcept { m_Compilation.m_FocusInstance.store(Instance); }

        std::shared_ptr<compilation::historical_entry::log> RequestCompile(const library::guid LibraryGUID, const xresource::full_guid& ResourceGUID)
        {
            if (auto Open = m_Compilation.FindOpenOrder(ResourceGUID)) return Open;
            m_mLibraryDB.FindAsReadOnly(LibraryGUID, [&](const std::unique_ptr<library_db>& Library)
            {
                Library->m_InfoByTypeDataBase.FindAsReadOnly(ResourceGUID.m_Type, [&](const std::unique_ptr<library_db::info_db>& InfoDB)
                {
                    InfoDB->m_InfoDataBase.FindAsWrite(ResourceGUID.m_Instance, [&](library_db::info_node& InfoNode)
                    {
                        Library->AddToCompilationQueueIfNeeded(*InfoDB, InfoNode, true, true);       // asked for by the person: also a generated resource that nothing lists now
                    });
                });
            });
            return m_Compilation.FindOpenOrder(ResourceGUID);
        }

        // An order is over (its compile ended, or it was cancelled before it started). When it was the last of its tree the tree is done: said to whoever listens.
        void FinishOrder(const std::uint64_t Order, const compilation::order_outcome Outcome) noexcept
        {
            if (auto Done = m_Compilation.m_Orders.End(Order, Outcome))
            {
                const auto Root = Done->m_Root;
                const auto Guid = Done->m_Guid;
                const auto Result = Done->m_Outcome;
                {
                    std::scoped_lock Lk(m_Compilation.m_TreesMutex);
                    m_Compilation.m_Trees.push_back(std::move(*Done));
                    if (m_Compilation.m_Trees.size() > compilation::instance::k_MaxTrees) m_Compilation.m_Trees.pop_front();
                }
                m_OnOrderDone.NotifyAll(*this, Root, Guid, Result);
            }
        }

        // Is this the order of a resource that was queued by itself (not by the compile of another)? The one an editor holds.
        bool IsRootOrder(const std::uint64_t Order) noexcept { return m_Compilation.m_Orders.IsRoot(Order); }

        // Cancels an order. The order of a resource cancels its whole tree (what its compile made too, and what it would still queue); the order of
        // something it made cancels just that. What waits in the queue leaves it and ends here; what runs (or is about to) has its compiler and everything
        // the compiler started ended. False when the order is over (or never was).
        bool CancelCompile(const std::uint64_t Order)
        {
            const auto Targets = m_Compilation.m_Orders.CancelTargets(Order);
            for (const auto T : Targets) CancelOne(T);
            return !Targets.empty();
        }

    private:
        void CancelOne(const std::uint64_t Order)
        {
            auto Log = m_Compilation.FindOrder(Order);
            if (!Log) return;

            compilation::entry Removed;
            bool               bWaiting = false;
            {
                xcontainer::lock::scope Lk(m_Compilation.m_Queue);
                for (auto& Level : m_Compilation.m_Queue.get())
                {
                    auto It = std::ranges::find(Level.m_Deque, Order, &compilation::entry::m_Order);
                    if (It == Level.m_Deque.end()) continue;
                    Removed  = *It;
                    Level.m_Deque.erase(It);
                    bWaiting = true;
                    break;
                }
            }

            if (!bWaiting)
            {
                compilation::RequestCancel(*Log);       // a worker has it: it ends the compiler (or does not start it)
                return;
            }

            {
                xcontainer::lock::scope Lk(*Log);
                Log->get().m_bCancel = true;
                Log->get().m_Result  = compilation::historical_entry::result::CANCELLED;
                Log->get().m_End     = std::chrono::steady_clock::now();
                Log->get().m_Log     = "[CANCELLED] before the compiler started\n";
            }
            getNodeInfo(Removed.m_gLibrary, Removed.m_FullGuid, [&](library_db::info_node& Node)
            {
                Node.m_State = (static_cast<std::uint8_t>(Node.m_State) & 1) ? library_db::info_node::state::BEEN_EDITED_ERRORS : library_db::info_node::state::ERRORS;
                Node.m_CancelledAt = std::filesystem::file_time_type::clock::now();
            });
            ReleaseBusy(Removed.m_gLibrary, Removed.m_FullGuid);
            {
                compilation::historical_entry Entry;
                Entry.m_Entry = Removed;
                Entry.m_Log   = Log;
                std::scoped_lock Lk(m_Compilation.m_Historical.m_Mutex);
                m_Compilation.m_Historical.m_List.emplace_back(std::move(Entry));
            }
            m_OnCompilationState.NotifyAll(*this, Removed.m_gLibrary, Removed.m_FullGuid, Log);
            FinishOrder(Order, compilation::order_outcome::cancelled);
        }

    public:

        //------------------------------------------------------------------------------------------------
        // Force every resource, in every library, back into the compilation queue - same "clear the
        // timestamps then let AddToCompilationQueueIfNeeded decide" trick RecompileResource already
        // uses for one resource, just walked across every info_node the same way Save() already walks
        // them (library -> plugin type -> info_node, direct range-for over the node map - UI-thread-
        // only, same established pattern, no extra locking beyond what FindAsReadOnly already gives).
        void RecompileAllResources()
        {
            for (auto& L : m_mLibraryDB)
            {
                for (auto& P : m_AssetPluginsDB.m_lPlugins)
                {
                    L.second->m_InfoByTypeDataBase.FindAsReadOnly(P.m_TypeGUID, [&](const std::unique_ptr<library_db::info_db>& Entry)
                    {
                        for (auto& I : Entry->m_InfoDataBase)
                        {
                            // Forced: with both times reset to the same NoFileTime() only a resource whose newest dependency
                            // resolved to a real file time was queued; one with no dependencies, or whose dependency paths
                            // did not resolve (e.g. a dependencies.txt written on Windows, lower-cased, read on a
                            // case-sensitive file system), was silently skipped and kept its old compiled data.
                            I.second.m_DescriptorTime = NoFileTime();
                            I.second.m_ResourceTime   = NoFileTime();
                            L.second->AddToCompilationQueueIfNeeded(*Entry, I.second, true);
                        }
                    });
                }
            }
        }

        //------------------------------------------------------------------------------------------------
        // Requeue only the resources currently known to have failed their last compile
        // (compilation::instance::m_Failed, populated by CompilingThreadWorker on FAILURE and never
        // cleared anywhere else today - it's a pure write-only log until now). Snapshots the map first
        // (RecompileResource's own FindAsWrite must not run while m_Failed's own mutex is held - no
        // ordering relationship is established between the two), then clears the failed set: a
        // resource that fails again re-adds itself the normal way, so this never hides a real, still-
        // broken resource - it just stops the menu from re-showing stale entries already requeued.
        void RecompileFailedResources()
        {
            std::vector<compilation::historical_entry> Failed;
            {
                std::scoped_lock lock(m_Compilation.m_Failed.m_Mutex);
                Failed.reserve(m_Compilation.m_Failed.m_Map.size());
                for (auto& [Guid, Entry] : m_Compilation.m_Failed.m_Map)
                    Failed.push_back(Entry);
                m_Compilation.m_Failed.m_Map.clear();
            }

            for (auto& E : Failed)
                RecompileResource(E.m_Entry.m_gLibrary, E.m_Entry.m_FullGuid);
        }

        //------------------------------------------------------------------------------------------------

        xresource::full_guid NewAsset(const library::guid LibraryGUID, xresource::full_guid ResourceGUID, const xresource::full_guid& ParentGUID, const std::string_view Name = {} )
        {
            assert(m_mLibraryDB.empty() == false);
            assert(ResourceGUID.m_Type.empty() == false);

            if (ResourceGUID.m_Instance.empty())
            {
                ResourceGUID.m_Instance.GenerateGUID();
            }

            // Get the name of the type
            std::string TypeName;
            if ( auto P = m_AssetPluginsDB.find(ResourceGUID.m_Type); P )
            {
                TypeName = P->m_TypeName;
            }
            // Descriptor-only types with no plugin config (e.g. xecs Prefab) are still registered as a
            // factory - without this the type folder comes out empty and info.txt lands in
            // Descriptors/<b0>/... instead of next to the type's own Descriptors/<TypeName>/... data.
            else if (auto pFactory = xresource_pipeline::factory_base::Find(ResourceGUID.m_Type); pFactory)
            {
                TypeName = pFactory->ResourceTypeName();
            }
            assert(TypeName.empty() == false);

            bool bFindLib = m_mLibraryDB.FindAsReadOnly(LibraryGUID, [&](const std::unique_ptr<library_db>& Library )
            {
                // TODO: The info path is completle incorrect
                std::wstring FinalPath = std::format(L"{}\\Descriptors\\{}\\{:02X}\\{:02X}\\{:X}.desc"
                    , Library->m_Library.m_Path
                    , xstrtool::To(TypeName)
                    , ResourceGUID.m_Instance.m_Value & 0xff
                    , (ResourceGUID.m_Instance.m_Value & 0xff00) >> 8
                    , ResourceGUID.m_Instance.m_Value
                );

                if (auto Err = CreatePath(FinalPath); Err)
                {
                    printf("Fail to create a directory [%s] with error [%s]\n", xstrtool::To(FinalPath).c_str(), std::string(Err.getMessage()).c_str()); std::fflush(stdout);
                    exit(1);
                }

                xresource_pipeline::info Info;
                Info.m_Name = Name;
                Info.m_Guid = ResourceGUID;
                if( ParentGUID.empty() == false ) Info.m_RscLinks.push_back(ParentGUID);


                FinalPath = std::format(L"{}\\info.txt", FinalPath);

                xproperty::settings::context Context;
                if ( auto Err = Info.Serialize( false, FinalPath, Context); Err)
                {
                    printf("Fail to serialize the info file [%s] with error [%s]\n", xstrtool::To(FinalPath).c_str(), std::string(Err.getMessage()).c_str()); std::fflush(stdout);
                    exit(1);
                }

                // Create a new asset. (The parents' child links are added after, outside the callback: this map is read-locked inside it, and reading
                // it again from there deadlocks as soon as another thread is queued to write it.)
                const auto RscLinks  = Info.m_RscLinks;
                const auto ChildGuid = Info.m_Guid;
                Library->m_InfoByTypeDataBase.FindAsReadOnlyOrCreate( ResourceGUID.m_Type, [&](std::unique_ptr<library_db::info_db>& InfoDB )
                {
                    InfoDB = std::make_unique<library_db::info_db>();
                }
                , [&](const std::unique_ptr<library_db::info_db>& InfoDB)
                {
                    InfoDB->m_InfoDataBase.Insert(ResourceGUID.m_Instance, [&](library_db::info_node& InfoNode)
                    {
                        InfoNode.m_Path   = std::move(FinalPath);
                        InfoNode.m_Info   = std::move(Info);
                        InfoNode.m_InfoChangeCount = 1;
                        m_ModificationCounter++;
                    });
                });

                // Insert all the child links (no lock of m_InfoByTypeDataBase is held here)
                for (const auto& LinkGuid : RscLinks)
                {
                    Library->m_InfoByTypeDataBase.FindAsReadOnlyOrCreate
                    ( LinkGuid.m_Type
                    , [&](std::unique_ptr<library_db::info_db>& Entry)
                    {
                        Entry = std::make_unique<library_db::info_db>();
                    }
                    , [&](const std::unique_ptr<library_db::info_db>& Entry)
                    {
                        Entry->m_InfoDataBase.FindAsWriteOrCreate
                        (LinkGuid.m_Instance
                        , [&](library_db::info_node&)
                        {
                            // No need to do anything special at creation side...
                        }
                        , [&](library_db::info_node& ParentInfoNode)
                        {
                            ParentInfoNode.m_lChildLinks.push_back({ ChildGuid });
                        });
                    });
                }
            });

            assert(bFindLib);

            // Keep m_RscToLibraryMap accurate for a resource created THIS session too - not just at
            // load time (EnsureLibraryLoaded's own population loop) - so the removal-safety check
            // (RemoveLibraryDependency) sees it without needing a reload first.
            m_RscToLibraryMap.Insert(ResourceGUID, [&](library::guid& Owner)
            {
                Owner = LibraryGUID;
            });

            return ResourceGUID;
        }

        //------------------------------------------------------------------------------------------------

        xresource::full_guid NewAsset(const xresource::type_guid ResourceType )
        {
            return NewAsset(m_ProjectGUID, xresource::full_guid{ {},ResourceType }, {0,0});
        }

        //------------------------------------------------------------------------------------------------
        // Raw Asset file operations (Rename/Move/Delete-to-Trash/Restore/Copy) - Phase 4 of the Asset
        // Browser window-split plan (see plan file lively-knitting-sifakis.md). Unlike
        // RenameDescriptor/MoveDescriptor/MoveToTrash above (which mutate the VIRTUAL descriptor tree,
        // in-memory-only until Save()), these touch REAL files in <Library>/Assets on disk immediately,
        // and must keep m_AssetDataBase (library_db's raw-path -> dependent-resource-guids reverse
        // index, see library_db's own top comment for the canonical lock order) and every dependent
        // resource's own Descriptor.txt in sync with that real move - a resource's Descriptor.txt is
        // the actual source of truth for "which raw file do I use" (dependencies.txt is only a
        // compiler-regenerated cache of it), confirmed by reading a real Descriptor.txt/dependencies.txt
        // pair side by side for this plan.

        // Lowercase + backslash - the m_AssetDataBase key (AssetPathKey, at the top of this file): every
        // dependencies.txt entry is keyed through it when m_AssetDataBase is populated - any raw path used
        // as an m_AssetDataBase key (from the UI, in whatever case/slash style the OS gives it) must go
        // through the same transform or FindAsWrite/FindForDelete silently miss a real match.
        static std::wstring NormalizeAssetPath(std::wstring Path) noexcept
        {
            return AssetPathKey(std::move(Path));
        }

        // Scoped text find-and-replace directly on one resource's Descriptor.txt - NOT a full
        // xproperty deserialize/mutate/reserialize round trip (deliberately simpler, and leaves every
        // OTHER line byte-for-byte untouched instead of risking a full reformat). Descriptor.txt is the
        // exact same generic, self-describing xproperty text format as dependencies.txt
        // (`"PropertyName" ;wstring "path\value"`), so this needs no per-plugin reflected-struct
        // knowledge at all - it just needs to find the line whose quoted `;wstring` value
        // case/slash-insensitively matches OldRelPath and swap in NewRelPath. Returns false (not a
        // hard error) if the file couldn't be read/written or the path wasn't actually referenced in
        // it - the caller logs that as a per-dependent failure and keeps going, per this whole
        // operation's own best-effort, not-all-or-nothing design.
        static bool PatchDescriptorAssetReference(const std::wstring& DescriptorPath, const std::wstring& OldRelPath, const std::wstring& NewRelPath) noexcept
        {
            std::ifstream In(std::filesystem::path(DescriptorPath), std::ios::binary);
            if (!In) return false;
            std::string Content((std::istreambuf_iterator<char>(In)), std::istreambuf_iterator<char>());
            In.close();

            // A pure per-character transform (lowercase only here - see below for why slashes are
            // handled separately) never changes byte length or shifts other characters - so any offset
            // found in this normalized copy maps 1:1 onto the ORIGINAL Content, letting the actual
            // replacement preserve the file's real bytes everywhere outside the matched value.
            std::string Normalized = Content;
            for (auto& C : Normalized) C = static_cast<char>(std::tolower(static_cast<unsigned char>(C)));

            auto NarrowOf = [](const std::wstring& W) noexcept
            {
                std::string S(W.size(), '\0');
                for (std::size_t i = 0; i < W.size(); ++i) S[i] = static_cast<char>(W[i]);
                return S;
            };

            // A quoted wstring value in this xtextfile format can appear in EITHER of two forms
            // depending on how it was originally authored - confirmed by directly reading a real
            // Descriptor.txt's raw bytes for this plan: a value typed via a Windows-style file-dialog
            // field stores a literal backslash ESCAPED as "\\" (e.g. "Assets\\NormalMap.png" - two
            // actual backslash bytes), while a value built programmatically by joining path segments
            // (e.g. during import) stores plain, unescaped forward slashes (e.g.
            // "Cache/Descriptors/.../bitmap.png"). Try the escaped-backslash form first (the more
            // common, user-facing case), then the forward-slash form - whichever is actually found
            // determines which style the replacement is written back in too, so the file's own
            // internal convention for THAT field isn't disturbed.
            const std::wstring PathLower = [&]() noexcept
            {
                std::wstring S = OldRelPath;
                std::ranges::transform(S, S.begin(), [](wchar_t c) noexcept { return static_cast<wchar_t>(std::towlower(c)); });
                return S;
            }();

            auto BuildBackslashEscaped = [](std::wstring S) noexcept
            {
                std::ranges::replace(S, L'/', L'\\');
                std::wstring Escaped;
                Escaped.reserve(S.size() * 2);
                for (wchar_t c : S) { if (c == L'\\') Escaped += L"\\\\"; else Escaped += c; }
                return Escaped;
            };
            auto BuildForwardSlash = [](std::wstring S) noexcept
            {
                std::ranges::replace(S, L'\\', L'/');
                return S;
            };

            const std::string NeedleBackslash = NarrowOf(BuildBackslashEscaped(PathLower));
            const std::string NeedleForward    = NarrowOf(BuildForwardSlash(PathLower));

            const std::string MarkerPrefix = ";wstring \"";
            std::size_t        ValueStart, ValueLen;
            std::wstring        NewValueWide;

            if (const auto Pos = Normalized.find(MarkerPrefix + NeedleBackslash); Pos != std::string::npos)
            {
                ValueStart   = Pos + MarkerPrefix.size();
                ValueLen     = NeedleBackslash.size();
                NewValueWide = BuildBackslashEscaped(NewRelPath);
            }
            else if (const auto Pos2 = Normalized.find(MarkerPrefix + NeedleForward); Pos2 != std::string::npos)
            {
                ValueStart   = Pos2 + MarkerPrefix.size();
                ValueLen     = NeedleForward.size();
                NewValueWide = BuildForwardSlash(NewRelPath);
            }
            else
            {
                return false;
            }

            if (ValueStart + ValueLen >= Content.size() || Content[ValueStart + ValueLen] != '"') return false;

            const std::string NewValueNarrow = NarrowOf(NewValueWide);
            Content.replace(ValueStart, ValueLen, NewValueNarrow);

            std::ofstream Out(std::filesystem::path(DescriptorPath), std::ios::binary | std::ios::trunc);
            if (!Out) return false;
            Out.write(Content.data(), static_cast<std::streamsize>(Content.size()));
            return true;
        }

        struct move_asset_file_result
        {
            bool                                                      m_bSuccess = false;
            std::string                                                m_Error    = {};   // top-level failure only (target exists, OS rename failed, library not found)
            std::vector<std::pair<xresource::full_guid, std::string>>  m_FailedDependents = {}; // best-effort, non-fatal per-dependent failures
        };

        // The one core primitive behind RenameAssetFile/MoveAssetFile/DeleteAssetFileToTrash/
        // RestoreAssetFileFromTrash - a rename is just a move within the same folder, and trash/restore
        // are just moves to/from a trash path, so all four share this exact flatten-lock + cascade
        // shape rather than four near-duplicate implementations. OldRelPath/NewRelPath are relative to
        // the LIBRARY ROOT (matching m_AssetDataBase::asset::m_Path's own convention - e.g.
        // L"Assets\\Textures\\wood.png" - NOT relative to the Assets subfolder alone), in whatever
        // case/slash style the caller has; normalized internally before use as a map key.
        move_asset_file_result MoveAssetFile(const library::guid LibraryGUID, const std::wstring& OldRelPath, const std::wstring& NewRelPath) noexcept
        {
            move_asset_file_result Result;

            const std::wstring OldKey = NormalizeAssetPath(OldRelPath);
            const std::wstring NewKey = NormalizeAssetPath(NewRelPath);

            const bool bFoundLib = m_mLibraryDB.FindAsReadOnly(LibraryGUID, [&](const std::unique_ptr<library_db>& Library)
            {
                const std::wstring OldFullPath = std::format(L"{}\\{}", Library->m_Library.m_Path, OldRelPath);
                const std::wstring NewFullPath = std::format(L"{}\\{}", Library->m_Library.m_Path, NewRelPath);

                std::error_code Ec;
                if (std::filesystem::exists(NewFullPath, Ec))
                {
                    Result.m_Error = "Target path already exists";
                    return;
                }

                // Always do the OS move BEFORE touching any descriptor - a descriptor must never be
                // rewritten to point at a location the real file hasn't reached yet.
                std::filesystem::create_directories(std::filesystem::path(NewFullPath).parent_path(), Ec);
                std::filesystem::rename(OldFullPath, NewFullPath, Ec);
                if (Ec)
                {
                    Result.m_Error = std::format("OS move failed: {}", Ec.message());
                    return;
                }

                // Flatten, not nested - same pattern MonitorAssetFileChangesPerPath's own fix uses (see
                // library_db's top comment): a short AssetDataBase lock to pop the old key's
                // m_lChildLinks out (entry physically removed), fully released before the cascade below
                // ever touches InfoByType/InfoData - never held simultaneously, not just reordered.
                std::vector<xresource::full_guid> ChildLinksCopy;
                Library->m_AssetDataBase.FindForDelete(OldKey, [&](library_db::asset& Asset)
                {
                    ChildLinksCopy = std::move(Asset.m_lChildLinks);
                });

                // No AssetDataBase lock held from here on - cascade to every dependent, best-effort
                // (collect failures, keep going, matching EmptyTrashcan/MoveToTrash's own "report,
                // don't roll back" shape for multi-item cascades). UI-thread-only (a user action or an
                // AI-issued CLI command), so the multi-key InfoData nesting here is the same already-
                // reviewed pattern EmptyTrashcan/MoveDescriptor use, not a new risk.
                for (auto& Dep : ChildLinksCopy)
                {
                    const bool bFoundType = Library->m_InfoByTypeDataBase.FindAsReadOnly(Dep.m_Type, [&](const std::unique_ptr<library_db::info_db>& InfoDB)
                    {
                        const bool bFoundInst = InfoDB->m_InfoDataBase.FindAsWrite(Dep.m_Instance, [&](library_db::info_node& InfoNode)
                        {
                            // Descriptor.txt is always the sibling of info.txt (info_node::m_Path) in
                            // the same .desc folder - same idiom CompilingThreadWorker already uses to
                            // derive a descriptor's own folder from m_Path.
                            std::wstring DescriptorPath = InfoNode.m_Path;
                            if (const auto Slash = DescriptorPath.find_last_of(L'\\'); Slash != std::wstring::npos)
                                DescriptorPath = DescriptorPath.substr(0, Slash + 1) + L"Descriptor.txt";

                            if (!PatchDescriptorAssetReference(DescriptorPath, OldKey, NewKey))
                                Result.m_FailedDependents.push_back({ Dep, "Could not patch Descriptor.txt (path not found in file, or read/write failure)" });

                            // Also update the IN-MEMORY dependency list (InfoNode.m_Dependencies.m_Assets,
                            // loaded from this resource's own dependencies.txt) to the new key - NOT
                            // just the on-disk Descriptor.txt. Confirmed the hard way, live: leaving
                            // this stale crashes the very next compile-completion pass for this
                            // resource - the existing incremental dependency-diff code (further down
                            // this file, in the resource-info refresh path) assumes every path it
                            // already has cached is still a valid m_AssetDataBase key until THAT code
                            // itself removes it; since this cascade already rekeyed m_AssetDataBase out
                            // from under it, that assumption breaks and it asserts. Keeping this list in
                            // sync closes the gap at its source instead.
                            for (auto& AssetPath : InfoNode.m_Dependencies.m_Assets)
                                if (AssetPathKey(AssetPath) == OldKey) { AssetPath = NewRelPath; std::ranges::replace(AssetPath, L'\\', L'/'); }

                            // Mark dirty / requeue for compile - same pattern RecompileResource uses.
                            // Immediate, not deferred to a later Save() - the real file already moved,
                            // same "real disk operation happens now" precedent NewAsset's own info.txt
                            // write already follows.
                            InfoNode.m_DescriptorTime = NoFileTime();
                            InfoNode.m_ResourceTime   = NoFileTime();
                            Library->AddToCompilationQueueIfNeeded(*InfoDB, InfoNode);
                        });
                        if (!bFoundInst) Result.m_FailedDependents.push_back({ Dep, "Dependent resource instance no longer exists (stale index)" });
                    });
                    if (!bFoundType) Result.m_FailedDependents.push_back({ Dep, "Dependent resource type no longer exists (stale index)" });
                }

                // Rekey AssetDataBase regardless of per-dependent failures above - the file really did
                // move either way, and a stale index is worse than a discoverable broken dependent
                // (it'll show ERRORS on its next compile). Only re-insert if something actually still
                // depends on it - an entry with zero child links isn't supposed to exist (matches
                // MonitorAssetFileChangesPerPath's own cleanup, which erases an entry once its links
                // empty out).
                if (!ChildLinksCopy.empty())
                {
                    Library->m_AssetDataBase.Insert(NewKey, [&](library_db::asset& Asset)
                    {
                        Asset.m_Path          = NewRelPath;
                        Asset.m_LastWriteTime = std::filesystem::last_write_time(NewFullPath, Ec);
                        Asset.m_lChildLinks   = std::move(ChildLinksCopy);
                    });
                }

                Result.m_bSuccess = true;
            });

            if (!bFoundLib) Result.m_Error = "Library not found";
            return Result;
        }

        // Where a "delete" for RelPath should land: <Library>\.trash\assets\<original relative path>
        // (NOT the same location as the virtual-tree Trash, which only tags a descriptor - a raw file
        // needs an actual filesystem move somewhere). Collision going INTO trash (an earlier delete
        // already left something at that exact trash path) gets a short disambiguating suffix.
        //
        // Deliberately a separate, PURE (read-only, no mutation) query - not folded into a
        // "DeleteAssetFileToTrash" method that both picks the trash path AND performs the move. The
        // xundo command layer's Redo() only ever sees its own command-line arguments (it has no access
        // to whatever BackupCurrenState computed, and BackupCurrenState itself runs before Redo, so it
        // can't know a path Redo would only decide at call time either) - so for Undo to later know
        // exactly where to restore FROM, the caller must call THIS first, mint the trash path into the
        // "DeleteAssetFileToTrash" command's own -TrashPath argument, and let Redo/Undo both just be
        // plain MoveAssetFile(RelPath, TrashPath) / MoveAssetFile(TrashPath, RelPath) calls - the exact
        // same "-Id pre-minted by the caller" shape CreateAsset/MakePrefab already use for their own
        // Redo-determinism, applied here to a path instead of a guid.
        std::wstring ComputeTrashPath(const library::guid LibraryGUID, const std::wstring& RelPath) const noexcept
        {
            std::wstring Result;
            m_mLibraryDB.FindAsReadOnly(LibraryGUID, [&](const std::unique_ptr<library_db>& Library)
            {
                std::filesystem::path TrashRel = std::filesystem::path(L".trash") / L"assets" / std::filesystem::path(RelPath);
                std::error_code       Ec;

                if (std::filesystem::exists(std::filesystem::path(Library->m_Library.m_Path) / TrashRel, Ec))
                {
                    const auto Stem = TrashRel.stem();
                    const auto Ext  = TrashRel.extension();
                    for (int i = 1; i < 1000; ++i)
                    {
                        auto Candidate = TrashRel.parent_path() / std::format(L"{}.{}{}", Stem.wstring(), i, Ext.wstring());
                        if (!std::filesystem::exists(std::filesystem::path(Library->m_Library.m_Path) / Candidate, Ec))
                        {
                            TrashRel = Candidate;
                            break;
                        }
                    }
                }

                Result = TrashRel.wstring();
            });
            return Result;
        }

        // Permanently empties a library's raw-file trash (<Library>/.trash/assets) - direct user
        // request: "The Trash folder should have an additional Red Button (Just like in the Resource
        // Tree Trash)... This red button will work the same way," mirroring EmptyTrashcan's own real,
        // irreversible, deliberately-NOT-undoable shape for the virtual descriptor tree's trash. Unlike
        // EmptyTrashcan, there is no in-memory index to walk/update first - a trashed raw file was never
        // added to m_AssetDataBase or any other index (dependency tracking only ever covers live Assets
        // paths, see GetDependentNames' own file-only scope), so this is a plain recursive filesystem
        // delete, nothing else. Empty string = success; a non-empty string is a real filesystem error
        // (e.g. a file still open/locked elsewhere), reported rather than silently swallowed.
        std::string EmptyAssetTrash(const library::guid LibraryGUID) const noexcept
        {
            std::string Result;
            const bool bFoundLibrary = m_mLibraryDB.FindAsReadOnly(LibraryGUID, [&](const std::unique_ptr<library_db>& Library)
            {
                const auto      TrashRoot = std::filesystem::path(Library->m_Library.m_Path) / L".trash" / L"assets";
                std::error_code Ec;
                if (std::filesystem::exists(TrashRoot, Ec))
                {
                    std::filesystem::remove_all(TrashRoot, Ec);
                    if (Ec) Result = std::format("Could not empty trash: {}", Ec.message());
                }
            });
            if (!bFoundLibrary) Result = "Library not found";
            return Result;
        }

        // How many OTHER resources reference RelPath (or, if RelPath is a folder, everything under it)
        // - the basis for warning a user (or an AI, via a command's own -Force escape hatch) before a
        // rename/move/delete that could leave dependents pointing at a stale/trashed location.
        // m_AssetDataBase has no enumeration/ForEach capability of its own (it's a hash map keyed by
        // normalized path, single-key lookups only), so a FOLDER's count is found by walking the REAL
        // files on disk under it and doing one single-key lookup per file - cheap, and reuses the exact
        // same NormalizeAssetPath the compiler and MoveAssetFile itself already key by, so the count
        // always matches what a move/delete would actually affect. Shared by both the UI (Asset Tree's
        // own confirmation dialog) and the command layer (RenameAssetFile/MoveAssetFile/
        // DeleteAssetFileToTrash's own -Force flag) so the two never drift apart on what counts as
        // "affects a dependent".
        std::size_t CountDependents(const library::guid LibraryGUID, const std::wstring& RelPath) const noexcept
        {
            std::size_t Total = 0;
            m_mLibraryDB.FindAsReadOnly(LibraryGUID, [&](const std::unique_ptr<library_db>& Library)
            {
                const std::filesystem::path FullPath = std::filesystem::path(Library->m_Library.m_Path) / RelPath;
                std::error_code Ec;

                auto CountOne = [&](const std::wstring& OneRelPath) noexcept
                {
                    const std::wstring Key = NormalizeAssetPath(OneRelPath);
                    Library->m_AssetDataBase.FindAsReadOnly(Key, [&](const library_db::asset& A) { Total += A.m_lChildLinks.size(); });
                };

                if (std::filesystem::is_directory(FullPath, Ec) && !Ec)
                {
                    for (auto& Entry : std::filesystem::recursive_directory_iterator(FullPath, Ec))
                    {
                        if (Ec) break;
                        std::error_code IsDirEc;
                        if (Entry.is_directory(IsDirEc) && !IsDirEc) continue;

                        std::error_code RelEc;
                        const std::filesystem::path RelFromLibRoot = std::filesystem::relative(Entry.path(), Library->m_Library.m_Path, RelEc);
                        if (!RelEc) CountOne(RelFromLibRoot.wstring());
                    }
                }
                else
                {
                    CountOne(RelPath);
                }
            });
            return Total;
        }

        // Full virtual "Root > Folder > ... > Name" path for a resource, root-to-leaf INCLUDING the
        // resource's own name - direct user correction on the dependent-hover tooltip: "show the entire
        // virtual path for the resource... otherwise the user will be confused" (a bare name alone can't
        // tell two same-named resources in different folders apart, or say where to actually find one in
        // the Resources tree). Walks UP via each node's own first non-trash folder-type parent link
        // (m_RscLinks), the same "one real parent" idiom virtual_tree_tab's own breadcrumb-building code
        // already relies on - stops naturally once a node has no folder-type parent link (the root).
        // Capped at 32 hops as a defensive guard against a cyclic parent chain - should never happen,
        // but a tooltip must never be able to hang the UI thread.
        std::string GetResourceVirtualPath(const library::guid LibraryGUID, xresource::full_guid Guid) const noexcept
        {
            std::vector<std::string> Segments;
            for (int Hops = 0; Hops < 32 && Guid.isValid(); ++Hops)
            {
                std::string          Name;
                xresource::full_guid Parent;
                const bool bFound = getInfo(LibraryGUID, Guid, [&](const xresource_pipeline::info& Info)
                {
                    Name = Info.m_Name.empty() ? "<unnamed>" : Info.m_Name;
                    for (auto& Link : Info.m_RscLinks)
                    {
                        if (Link.m_Type == xresource_editor::folder::type_guid_v && Link.m_Instance.m_Value != xresource_editor::folder::trash_guid_v.m_Instance.m_Value)
                        {
                            Parent = Link;
                            break;
                        }
                    }
                });
                if (!bFound) break;
                Segments.push_back(std::move(Name));
                Guid = Parent;
            }

            std::string Result;
            for (auto It = Segments.rbegin(); It != Segments.rend(); ++It)
            {
                if (!Result.empty()) Result += " > ";
                Result += *It;
            }
            return Result;
        }

        // Up to MaxCount full virtual PATHS (see GetResourceVirtualPath above) for resources that
        // directly depend on RelPath - a single FILE, not a folder (unlike CountDependents above this
        // deliberately does not recurse; it backs a per-file hover tooltip in the Asset Tree, direct
        // user request: "on hover for the files you could open a hint popup showing which resources are
        // using that file... (bound the list just in case)"). TotalOut receives the FULL dependent count
        // even when the returned list itself was capped to MaxCount, so the caller can show "+N more"
        // rather than silently truncating.
        struct file_dependent
        {
            xresource::full_guid    m_Guid;
            std::string             m_Path;         // its full virtual path (see GetResourceVirtualPath)
        };

        std::vector<std::string> GetDependentNames(const library::guid LibraryGUID, const std::wstring& RelPath, std::size_t MaxCount, std::size_t& TotalOut) const noexcept
        {
            std::vector<std::string> Result;
            for (auto& D : GetDependents(LibraryGUID, RelPath, MaxCount, TotalOut)) Result.push_back(D.m_Path);
            return Result;
        }

        // The same, with the guid of each resource (what the "Find Resource" and "Open Resource" items of the menu of a file act on).
        std::vector<file_dependent> GetDependents(const library::guid LibraryGUID, const std::wstring& RelPath, std::size_t MaxCount, std::size_t& TotalOut) const noexcept
        {
            std::vector<file_dependent> Result;
            TotalOut = 0;

            // Flatten, not nested (real lock-order assert caught this live - see
            // xcontainer_unordered_lockless_map.h's own debug_lock_order_stack): AssetDataBase is level
            // 2 and must always be innermost/LAST, never a container for a further nested lock -
            // GetResourceVirtualPath below acquires InfoByType/InfoData (level 1) via getInfo, so it must
            // run AFTER the AssetDataBase lock has already been released, not from within its own
            // callback. Copy the child-link list out under a short AssetDataBase-only lock, then resolve
            // paths afterward with no AssetDataBase lock held - the exact same pattern MoveAssetFile's
            // own cascade uses.
            std::vector<xresource::full_guid> ChildLinksCopy;
            m_mLibraryDB.FindAsReadOnly(LibraryGUID, [&](const std::unique_ptr<library_db>& Library)
            {
                const std::wstring Key = NormalizeAssetPath(RelPath);
                Library->m_AssetDataBase.FindAsReadOnly(Key, [&](const library_db::asset& A) { ChildLinksCopy = A.m_lChildLinks; });
            });

            TotalOut = ChildLinksCopy.size();
            for (auto& Guid : ChildLinksCopy)
            {
                if (Result.size() >= MaxCount) break;
                Result.push_back({ Guid, GetResourceVirtualPath(LibraryGUID, Guid) });
            }
            return Result;
        }

        // The library that has a file a descriptor names ("Assets/Folder/file.png", relative to its library, or a full path), and the path of the file relative to that library (Assets\Folder\file.png).
        bool ResolveAssetFile(const std::wstring& Path, library::guid& OutLibrary, std::wstring& OutLibraryRelPath) noexcept
        {
            if (Path.empty()) return false;
            std::error_code Ec;
            bool bFound = false;
            std::wstring Normalized = Path;
#ifndef _WIN32
            std::replace(Normalized.begin(), Normalized.end(), L'\\', L'/');             // a path written on Windows ("Assets\Textures\a.png"): std::filesystem here would take it for one name
#endif
            for (auto& L : m_mLibraryDB)
            {
                const std::filesystem::path Root = L.second->m_Library.m_Path;
                const std::filesystem::path Given(Normalized);
                const auto Candidate = Given.is_absolute() ? Given : Root / Given;
                if (!std::filesystem::exists(Candidate, Ec)) continue;
                const auto Rel = Candidate.lexically_normal().lexically_relative(Root.lexically_normal());
                if (Rel.empty() || *Rel.begin() == L"..") continue;
                OutLibrary        = L.first;
                OutLibraryRelPath = Rel.wstring();
                bFound            = true;
                break;
            }
            return bFound;
        }

        // Simplest of the four: a fresh copy has no dependents by construction (nothing could
        // reference a path that didn't exist a moment ago), so there is no AssetDataBase entry to move
        // and no cascade at all - deliberately does NOT insert an empty-child-links AssetDataBase entry
        // for the new path (an entry with zero dependents isn't supposed to exist, matching
        // MoveAssetFile's own rule above); it'll be created normally the first time some resource
        // actually references it.
        move_asset_file_result CopyAssetFile(const library::guid LibraryGUID, const std::wstring& SourceRelPath, const std::wstring& NewRelPath) noexcept
        {
            move_asset_file_result Result;

            const bool bFoundLib = m_mLibraryDB.FindAsReadOnly(LibraryGUID, [&](const std::unique_ptr<library_db>& Library)
            {
                const std::wstring SourceFullPath = std::filesystem::path(SourceRelPath).is_absolute() ? SourceRelPath : std::format(L"{}\\{}", Library->m_Library.m_Path, SourceRelPath);      // (absolute: from outside the project)
                const std::wstring NewFullPath    = std::format(L"{}\\{}", Library->m_Library.m_Path, NewRelPath);

                std::error_code Ec;
                if (std::filesystem::exists(NewFullPath, Ec))
                {
                    Result.m_Error = "Target path already exists";
                    return;
                }
                const bool bFolder = std::filesystem::is_directory(SourceFullPath, Ec);
                if (const auto In = std::filesystem::weakly_canonical(NewFullPath, Ec).lexically_relative(std::filesystem::weakly_canonical(SourceFullPath, Ec)); bFolder && !In.empty() && *In.begin() != L"..")
                {
                    Result.m_Error = "A folder cannot be copied into itself";
                    return;
                }

                std::filesystem::create_directories(std::filesystem::path(NewFullPath).parent_path(), Ec);
                if (bFolder) std::filesystem::copy(SourceFullPath, NewFullPath, std::filesystem::copy_options::recursive, Ec);
                else         std::filesystem::copy_file(SourceFullPath, NewFullPath, Ec);
                if (Ec)
                {
                    Result.m_Error = std::format("OS copy failed: {}", Ec.message());
                    return;
                }

                Result.m_bSuccess = true;
            });

            if (!bFoundLib) Result.m_Error = "Library not found";
            return Result;
        }

        //------------------------------------------------------------------------------------------------

        // Loads (or, if already known, just reference-counts) ONE library at LibraryPath, recursively
        // resolving its own m_ParentLibraries dependencies FIRST - same state-machine-plus-recursion
        // shape as xecs::scene::details::EnsureLoaded ("Multi-library project model" plan section):
        // Unloaded -> WaitingForParents -> Loading -> Active/Failed, with a library still
        // WaitingForParents/Loading being revisited treated as a live dependency cycle, exactly
        // mirroring the scene loader's own two-state check. bIsRootProject is true for exactly the
        // one library OpenProject calls this for directly - a dependency (bIsRootProject=false)
        // never reads its own m_Libraries (project membership is the ROOT's own concern only; a
        // library used as someone's dependency doesn't inject its own membership list).
        //
        // Deliberately never nests a m_mLibraryDB container call inside another one's own callback -
        // every recursive call into this function happens at "top level" between container calls,
        // not from inside an Insert/FindAsWrite lambda. This is the exact class of bug already found
        // and fixed once in this codebase (MonitorAssetFileChangesPerPath's real cross-thread lock
        // inversion, library_db's own top-comment) - not repeating it here, even though
        // xcontainer::unordered_lockless_map's actual re-entrancy guarantees were not exhaustively
        // re-verified for this specific nested-nested case.
        // Virtual resources used to keep their descriptors in Cache\Descriptors (rewritten by each compile, not in git). They are ordinary
        // descriptors of Descriptors\ now (their Info.txt links the owner as the parent): this moves the Info.txt and Descriptor.txt of each one.
        // The other files of such a folder (the pixels a font generated) are generated data and stay in the cache. One already in Descriptors\ wins.
        static void MigrateVirtualDescriptors(const std::wstring& LibraryPath) noexcept
        {
            namespace fs = std::filesystem;
            std::error_code Ec;
            const fs::path  Old = fs::path(LibraryPath) / L"Cache" / L"Descriptors";
            if (!fs::is_directory(Old, Ec)) return;

            std::vector<fs::path> Folders;
            for (auto It = fs::recursive_directory_iterator(Old, Ec); !Ec && It != fs::recursive_directory_iterator(); It.increment(Ec))
                if (It->is_directory(Ec) && It->path().extension() == L".desc") Folders.push_back(It->path());

            for (auto& Folder : Folders)
            {
                if (fs::file_size(Folder / L"Info.txt", Ec) == 0 || Ec) continue;        // no Info (or an empty one): a leftover that never was a resource
                const fs::path Dest = fs::path(LibraryPath) / L"Descriptors" / fs::relative(Folder, Old, Ec);
                fs::create_directories(Dest, Ec);
                for (auto* pName : { L"Info.txt", L"Descriptor.txt" })
                {
                    if (!fs::exists(Folder / pName, Ec)) continue;
                    if (fs::exists(Dest / pName, Ec)) fs::remove(Folder / pName, Ec);
                    else                              fs::rename(Folder / pName, Dest / pName, Ec);
                }
            }
        }

        //------------------------------------------------------------------------------------------------

        xerr EnsureLibraryLoaded(std::wstring LibraryPath, bool bExplicitRequest, bool bIsRootProject, library::guid& OutGuid) noexcept
        {
            std::printf("[MultiLib] ENTER EnsureLibraryLoaded path='%ls' root=%d\n", LibraryPath.c_str(), bIsRootProject ? 1 : 0); std::fflush(stdout);
            const compilation::instance::load_scope Loading(m_Compilation);        // no compilation starts until the load ends
            library Library;
            {
                xtextfile::stream Stream;
                if (auto Err = Stream.Open(true, std::format(L"{}\\Project.config\\Library.config.txt", LibraryPath), xtextfile::file_type::TEXT); Err)
                    return Err;

                xproperty::settings::context Context;
                if (auto Err = xproperty::sprop::serializer::Stream(Stream, Library, Context); Err)
                    return Err;

                // Fix to the proper path - paths are computed from LibraryPath (this library's own
                // location), never trusted/read from disk except m_Path itself.
                Library.m_Path               = LibraryPath;
                Library.m_UserDescriptorPath = std::format(L"{}\\Descriptors", Library.m_Path);
                Library.m_ResourcePath       = std::format(L"{}\\Cache\\Resources\\Platforms\\WINDOWS", Library.m_Path);
                Library.m_bRootProject       = bIsRootProject; // always derived from OUR call context, never trusted from disk

                if (false == std::filesystem::exists(Library.m_ResourcePath))       create_directory_path(Library.m_ResourcePath);
                if (false == std::filesystem::exists(Library.m_UserDescriptorPath)) create_directory_path(Library.m_UserDescriptorPath);

                MigrateVirtualDescriptors(Library.m_Path);
            }

            OutGuid = Library.m_GUID;

            // Already known (either fully Active from an earlier call, or still being resolved
            // higher up the current recursion stack)?
            bool bAlreadyKnown = false;
            xerr Result;
            m_mLibraryDB.FindAsWrite(Library.m_GUID, [&](std::unique_ptr<library_db>& Existing)
            {
                bAlreadyKnown = true;
                if (Existing->m_ResidencyState == library_db::residency_state::WaitingForParents ||
                    Existing->m_ResidencyState == library_db::residency_state::Loading)
                {
                    Result = xerr::create<xerr::default_states::FAILURE, "Library dependency cycle detected">();
                    return;
                }
                if (bExplicitRequest) Existing->m_ExplicitRequests++;
                else                  Existing->m_DependentLibraryCount++;
            });
            if (bAlreadyKnown) return Result;

            // Not known yet - need the dependency AND (root only) membership lists to recurse into
            // below, but Library itself is about to be moved into the map below (library is move-only
            // - no copy constructor - so a real vector<library> copy isn't an option either way).
            // BOTH lists must survive inside the stored library_db::m_Library afterward - not just
            // m_ParentLibraries (future cycle-checking/introspection needs it), but m_Libraries too,
            // since SaveLibraryConfig (AddLibraryDependency, etc.) re-serializes the STORED copy: an
            // earlier version of this code moved m_Libraries out here "because project membership
            // doesn't need post-load retention," which was true right up until SaveLibraryConfig
            // started writing that same stored copy back to disk - at which point a destructive move
            // here silently zeroed the real project's own Libraries[] block on the very first
            // AddLibraryDependency call (caught live, see this comment's own paper trail). So both
            // lists are field-copied (GUID+Path only) into local recursion targets, leaving the
            // originals on Library intact to travel into the map below.
            auto CopyGuidPathStubs = [](std::vector<library>& Src)
            {
                std::vector<library> Out;
                Out.reserve(Src.size());
                for (auto& Item : Src)
                {
                    library Stub;
                    Stub.m_GUID = Item.m_GUID;
                    Stub.m_Path = Item.m_Path;
                    Out.push_back(std::move(Stub));
                }
                return Out;
            };
            std::vector<library> Dependencies = CopyGuidPathStubs(Library.m_ParentLibraries);
            std::vector<library> Members       = bIsRootProject ? CopyGuidPathStubs(Library.m_Libraries) : std::vector<library>{};

            m_mLibraryDB.Insert(Library.m_GUID, [&](std::unique_ptr<library_db>& NewDB)
            {
                NewDB = std::make_unique<library_db>(m_Compilation);
                NewDB->m_ResidencyState = library_db::residency_state::WaitingForParents;
                if (bExplicitRequest) NewDB->m_ExplicitRequests++; else NewDB->m_DependentLibraryCount++;
                NewDB->m_Library = std::move(Library);
            });

            // Recurse into dependencies FIRST (top-level calls, not nested in the Insert above) -
            // load order and the cycle backstop above both fall out of this, no separate topo-sort.
            xerr FirstError;
            for (auto& Dep : Dependencies)
            {
                library::guid DepGuid;
                if (auto Err = EnsureLibraryLoaded(Dep.m_Path, /*bExplicitRequest*/ false, /*bIsRootProject*/ false, DepGuid); Err && !FirstError)
                    FirstError = Err;
            }

            m_mLibraryDB.FindAsWrite(OutGuid, [&](std::unique_ptr<library_db>& DB)
            {
                DB->m_ResidencyState = FirstError ? library_db::residency_state::Failed : library_db::residency_state::Loading;
            });
            if (FirstError) return FirstError;

            // Dependencies resolved - now bootstrap THIS library's own asset scan + file watcher
            // (the heavy, previously-single-library-only work OpenProject used to do inline).
            std::printf("[MultiLib] before process_info_job for guid=%llX\n", (unsigned long long)OutGuid.m_Instance.m_Value); std::fflush(stdout);
            // Submitted under the lock, waited for without it: whatever the scan's workers run meanwhile may need the library database (a job waiting for its
            // own tasks runs other jobs, xscheduler::task_group::join)
            process_info_job* pProcessInfoJob = nullptr;
            m_mLibraryDB.FindAsWrite(OutGuid, [&](std::unique_ptr<library_db>& DB)
            {
                DB->m_pProcessInfoJob = std::make_unique<process_info_job>();
                DB->m_pProcessInfoJob->setup(*this, *DB, {});
                pProcessInfoJob = DB->m_pProcessInfoJob.get();

                xscheduler::g_System.SubmitJob(*DB->m_pProcessInfoJob);
            });
            while (pProcessInfoJob->m_State != process_info_job::state::DONE)
                std::this_thread::sleep_for(std::chrono::milliseconds(100));

            m_mLibraryDB.FindAsWrite(OutGuid, [&](std::unique_ptr<library_db>& DB)
            {
                // Register every resource this library just scanned into the global "which library
                // owns this resource" lookup (m_RscToLibraryMap) - needed by RemoveLibraryDependency's
                // own removal-safety check (see the "Multi-library project model" plan section) to
                // resolve a bare xresource::full_guid found inside some OTHER resource's own
                // m_Dependencies.m_Resources back to a library. Done HERE, not inside
                // process_info_job's own scan, because library_mgr (and so m_RscToLibraryMap) is
                // still an incomplete type at the point process_info_job is defined earlier in this
                // file - EnsureLibraryLoaded is a library_mgr member, so it's complete here. Insert is
                // insert-only (a resource's owning library never changes across a re-scan).
                for (auto& TypeEntry : DB->m_InfoByTypeDataBase)
                {
                    for (auto& NodeEntry : TypeEntry.second->m_InfoDataBase)
                    {
                        m_RscToLibraryMap.Insert(NodeEntry.second.m_Info.m_Guid, [&](library::guid& Owner)
                        {
                            Owner = DB->m_Library.m_GUID;
                        });
                    }
                }

                // The scan met the virtual resources before the resources that list them (library_db::m_VirtualRefs is only complete now):
                // the ones that need a compile are queued here, in the order of the chain. One whose owner is queued waits for it, one nothing
                // lists (unused) is not compiled (library_db::IsBlockedVirtual).
                {
                    std::vector<std::pair<int, std::pair<library_db::info_db*, library_db::info_node*>>> Virtuals;
                    for (auto& TypeEntry : DB->m_InfoByTypeDataBase)
                        for (auto& NodeEntry : TypeEntry.second->m_InfoDataBase)
                            if (library_db::IsVirtual(NodeEntry.second) && !DB->HasNoCompiler(NodeEntry.second.m_Info.m_Guid.m_Type))
                                Virtuals.push_back({ DB->getQueueIndexFromType(NodeEntry.second.m_Info.m_Guid.m_Type), { TypeEntry.second.get(), &NodeEntry.second } });
                    std::ranges::stable_sort(Virtuals, {}, [](auto& V) { return V.first; });
                    for (auto& V : Virtuals) DB->AddToCompilationQueueIfNeeded(*V.second.first, *V.second.second);
                }

                DB->m_FileMonitorChanges = std::make_unique<file_monitor_changes>(m_AssetPluginsDB, *DB);
                DB->m_ResidencyState     = library_db::residency_state::Active;
            });
            std::printf("[MultiLib] after process_info_job for guid=%llX\n", (unsigned long long)OutGuid.m_Instance.m_Value); std::fflush(stdout);

            // Root/trash folder bootstrap - per-LIBRARY now (every library gets its own, keyed by
            // its own GUID), not just once for the whole project like the old size()==1 proxy check
            // used to assume back when only one library could ever exist.
            {
                auto RootName = LibraryPath;
                RootName = RootName.substr(RootName.find_last_of(L"\\/") + 1);           // either separator: a path of this system ('/' on Linux) or one written on Windows
                RootName = RootName.substr(0, RootName.rfind(L'.'));

                bool bHasRootFolder = false;
                const xresource::full_guid RootGUID = { OutGuid.m_Instance, folder::type_guid_v };
                m_mLibraryDB.FindAsReadOnly(OutGuid, [&](const std::unique_ptr<library_db>& DB)
                {
                    DB->m_InfoByTypeDataBase.FindAsReadOnly(RootGUID.m_Type, [&](const std::unique_ptr<library_db::info_db>& Info)
                    {
                        bHasRootFolder = Info->m_InfoDataBase.FindAsWrite(RootGUID.m_Instance, [&](library_db::info_node& Node)
                        {
                            Node.m_Info.m_Name = xstrtool::To(RootName);
                            bHasRootFolder     = true;
                        });
                    });
                });
                std::printf("[MultiLib] before root NewAsset, bHasRootFolder=%d\n", bHasRootFolder ? 1 : 0); std::fflush(stdout);
                if (bHasRootFolder == false) NewAsset(OutGuid, RootGUID, { 0,0 }, xstrtool::To(RootName));
                std::printf("[MultiLib] after root NewAsset\n"); std::fflush(stdout);

                bool bHasTrashcan = false;
                m_mLibraryDB.FindAsReadOnly(OutGuid, [&](const std::unique_ptr<library_db>& DB)
                {
                    DB->m_InfoByTypeDataBase.FindAsReadOnly(xresource_editor::folder::trash_guid_v.m_Type, [&](const std::unique_ptr<library_db::info_db>& Info)
                    {
                        bHasTrashcan = Info->m_InfoDataBase.FindAsReadOnly(xresource_editor::folder::trash_guid_v.m_Instance, [&](const library_db::info_node&){});
                    });
                });
                std::printf("[MultiLib] before trash NewAsset, bHasTrashcan=%d\n", bHasTrashcan ? 1 : 0); std::fflush(stdout);
                if (bHasTrashcan == false) NewAsset(OutGuid, xresource_editor::folder::trash_guid_v, RootGUID, "Trash");
                std::printf("[MultiLib] after trash NewAsset\n"); std::fflush(stdout);
            }
            std::printf("[MultiLib] EXIT root/trash bootstrap for guid=%llX\n", (unsigned long long)OutGuid.m_Instance.m_Value); std::fflush(stdout);

            // Root project only: this is also where PROJECT MEMBERSHIP (as opposed to a library's
            // own dependency edges) actually gets resolved - recursing into every library this
            // project declares itself made of, each pulling in ITS OWN dependencies the same way.
            for (auto& Member : Members)
            {
                library::guid MemberGuid;
                if (auto Err = EnsureLibraryLoaded(Member.m_Path, /*bExplicitRequest*/ true, /*bIsRootProject*/ false, MemberGuid); Err && !FirstError)
                    FirstError = Err;
            }

            return FirstError;
        }

        //------------------------------------------------------------------------------------------------

        // Write-back counterpart to EnsureLibraryLoaded's own read - same Serialize(isReading,...)
        // pattern xresource_pipeline_dependencies.h's own dependencies::Serialize uses for both
        // directions. Lib is expected to be the library_mgr's OWN stored copy (library_db::m_Library),
        // so its m_bRootProject flag is already correct and m_Libraries only actually gets written for
        // the one root project entry, exactly like m_Libraries' own member_dynamic_flags intends.
        xerr SaveLibraryConfig(library& Lib) noexcept
        {
            xtextfile::stream Stream;
            if (auto Err = Stream.Open(false, std::format(L"{}\\Project.config\\Library.config.txt", Lib.m_Path), xtextfile::file_type::TEXT); Err)
                return Err;

            xproperty::settings::context Context;
            if (auto Err = xproperty::sprop::serializer::Stream(Stream, Lib, Context); Err)
                return Err;

            return {};
        }

        //------------------------------------------------------------------------------------------------

        // Transitive m_ParentLibraries closure starting from Roots (BFS), walking only currently-
        // loaded libraries (m_mLibraryDB) - a library's Path lives only inside another library's own
        // m_ParentLibraries entry pointing at it, unlike a scene's fixed-folder-derivable Descriptor
        // path, so there's no generic way to read an arbitrary UNLOADED library's config from just its
        // guid. Documented limitation, not silently hidden - correct for the common case (every
        // library actually in play this session is loaded). Lives here (not in E29's own command
        // layer) so BOTH the command layer AND the generic, shared Asset Browser UI (xresource_editor, used by 8
        // examples) can walk the same graph without either depending on the other - E29_Commands_
        // LibraryDependency.h calls this directly instead of keeping its own private copy.
        void CollectTransitiveLibraryParents(const std::vector<library::guid>& Roots, library::guid Skip, std::vector<library::guid>& Out) noexcept
        {
            Out.clear();
            std::vector<library::guid> Stack = Roots;
            while (!Stack.empty())
            {
                const auto Cur = Stack.back();
                Stack.pop_back();
                if (!Skip.empty() && Cur == Skip) continue;
                if (std::find(Out.begin(), Out.end(), Cur) != Out.end()) continue;
                Out.push_back(Cur);

                m_mLibraryDB.FindAsReadOnly(Cur, [&](const std::unique_ptr<library_db>& DB)
                {
                    for (auto& Parent : DB->m_Library.m_ParentLibraries)
                        Stack.push_back(Parent.m_GUID);
                });
            }
        }

        // Is a resource owned by TargetLibrary a LEGAL reference target for a resource owned by
        // HostLibrary - "Resources can have a dependency to other resources... as long as the other
        // resources are part of the dependency chain... it is a rule that must be observed and forced
        // compliance" (direct user requirement, mirroring the entity-reference precedent one level up
        // at the library graph instead of the scene graph). True iff TargetLibrary IS HostLibrary, or
        // is reachable by walking HostLibrary's own m_ParentLibraries edges.
        bool IsLibraryLegalReferenceTarget(library::guid HostLibrary, library::guid TargetLibrary) noexcept
        {
            if (HostLibrary == TargetLibrary) return true;
            std::vector<library::guid> Reachable;
            CollectTransitiveLibraryParents(std::vector<library::guid>{ HostLibrary }, library::guid{}, Reachable);
            return std::find(Reachable.begin(), Reachable.end(), TargetLibrary) != Reachable.end();
        }

        xerr OpenProject( std::wstring_view ProjectPath )
        {
            assert(m_mLibraryDB.empty());

            m_ProjectPath = ProjectPath;

            //
            // Set this for the properties system... default path
            //
            xproperty::member_ui<std::wstring>::g_CurrentPath = std::format(L"{}\\Assets", m_ProjectPath );

            //
            // Set the current directory to the asset folder
            //
            SetCurrentDirectory((std::wstring(ProjectPath) + L"\\Assets").c_str());

            //
            // Setup the asset plugins
            //
            m_AssetPluginsDB.SetupProject(m_ProjectPath);

            //
            // Build the plugin icon atlas (xresource_editor_plugin_icon_atlas.h) - every plugin's icon.png packed
            // into one CPU xbitmap + per-plugin UV rects. Deliberately headless: this library_mgr
            // must stay usable with no GPU device/render context at all (batch/CLI tools), so the
            // actual GPU texture upload does NOT happen here - it happens lazily, on the Asset
            // Browser's own rendering side (asset_browser::Render, xresource_editor_asset_browser.h), the first
            // time any browser instance actually needs to draw an icon. Non-fatal: a failure here
            // (e.g. a plugin missing its icon.png) just leaves that plugin's icon blank, it
            // shouldn't block opening the project.
            if (auto Err = BuildPluginIconAtlas(m_AssetPluginsDB); Err)
                std::cerr << "Warning: " << Err.getMessage() << "\n";

            //
            // Prepare compilation queues
            //
            m_Compilation.AllocateQueues(m_AssetPluginsDB.RecomputePluginGroups());
            const compilation::instance::load_scope Loading(m_Compilation);        // nothing compiles until the project is open (the libraries, the plugins' types)

            //
            // Load the root library (this project itself) and, recursively, every library it
            // declares as a member plus every dependency those pull in - see EnsureLibraryLoaded.
            //
            library::guid RootGuid;
            if (auto Err = EnsureLibraryLoaded(std::wstring(ProjectPath), /*bExplicitRequest*/ true, /*bIsRootProject*/ true, RootGuid); Err)
                return Err;

            m_ProjectGUID = RootGuid;

            //
            // Insert all the plugins found in the libraries (now covers every library that was
            // loaded above, not just the one root - this loop already iterated the whole map, no
            // change needed here beyond the map itself now potentially holding more than one entry).
            //
            for(auto& L : m_mLibraryDB )
            {
                for ( auto& P : m_AssetPluginsDB.m_lPlugins )
                {
                    L.second->m_InfoByTypeDataBase.FindAsReadOnlyOrCreate
                    ( P.m_TypeGUID
                    , [&](std::unique_ptr<library_db::info_db>& Entry)
                    {
                        Entry = std::make_unique<library_db::info_db>();
                        Entry->m_TypeGUID = P.m_TypeGUID;
                    }
                    ,[](const std::unique_ptr<library_db::info_db>&){}
                    );
                }
            }

            //
            // Notify that we have open a new project
            //
            m_OnOpenProjectEvent.NotifyAll(*this);

            return {};
        }

        //------------------------------------------------------------------------------------------------

        void Save(xproperty::settings::context& Context )
        {
            if ( !isReadyToSave() ) return;

            for (auto& L : m_mLibraryDB)
            {
                for (auto& P : m_AssetPluginsDB.m_lPlugins)
                {
                    L.second->m_InfoByTypeDataBase.FindAsReadOnly
                    ( P.m_TypeGUID
                    , [&](const std::unique_ptr<library_db::info_db>& Entry)
                    {
                        for ( auto& I : Entry->m_InfoDataBase )
                        {
                            if (I.second.m_InfoChangeCount != 0)
                            {
                                auto& FileName = I.second.m_Path;
                                if ( auto Err = I.second.m_Info.Serialize(false, FileName.c_str(), Context); Err )
                                {
                                    printf("Fail to save info file [%s] with error[%s]", xstrtool::To(FileName).c_str(), std::string(Err.getMessage()).c_str() );
                                }
                                else
                                {
                                    I.second.m_InfoChangeCount = 0;
                                }
                            }
                        }
                    });
                }
            }

            m_ModificationCounter = 0;
        }

        //------------------------------------------------------------------------------------------------

        bool isReadyToSave() const noexcept
        {
            return m_ModificationCounter != 0;
        }

        //------------------------------------------------------------------------------------------------

        void CloseProject()
        {
            m_OnCloseProjectEvent.NotifyAll(*this);

            // Explicitly tear down each library's own background work BEFORE the map itself is
            // cleared, in a controlled, known order - rather than leaving it to whatever order
            // unique_ptr destruction happens to run in inside the map's internal storage. This
            // matters more now than it used to: with N libraries (Phase A, "Multi-library project
            // model") there are N independent file watchers/scan jobs to stop, not one.
            // file_monitor_changes' own destructor already stops its threads cleanly (m_bRunning +
            // CancelSynchronousIo + join, see its own destructor) - resetting it here just makes
            // that happen NOW, in this order, instead of implicitly during clear().
            // STILL NOT FIXED (same TODO, narrowed rather than closed): the single, PROJECT-WIDE
            // m_Compilation queue may still have in-flight or queued work referencing a library_db
            // that's about to be destroyed below - there is no Stop()/WaitIdle() on compilation::
            // instance to drain it first. Flagging this rather than silently leaving the old TODO
            // comment gone as if it were resolved.
            for (auto& L : m_mLibraryDB)
            {
                L.second->m_FileMonitorChanges.reset();
                L.second->m_pProcessInfoJob.reset();
            }

            m_mLibraryDB.clear();
        }

        //------------------------------------------------------------------------------------------------

        void add_watch(const std::filesystem::path& path, std::unordered_map<HANDLE, std::filesystem::path>& watch_descriptors)
        {
            HANDLE hSubDir = CreateFile
            ( path.c_str()
            , FILE_LIST_DIRECTORY
            , FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE
            , NULL
            , OPEN_EXISTING
            , FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED
            , NULL
            );

            if (hSubDir == INVALID_HANDLE_VALUE) 
            {
                std::cerr << "Error adding watch for " << path << std::endl;
            }
            else 
            {
                watch_descriptors[hSubDir] = path;
                std::cout << "Watching: " << path << std::endl;
            }
        }

        //------------------------------------------------------------------------------------------------

        xdelegate::thread_safe<library_mgr&> m_OnOpenProjectEvent;
        xdelegate::thread_safe<library_mgr&> m_OnCloseProjectEvent;
        xdelegate::thread_safe<library_mgr&, library::guid, xresource::full_guid, std::shared_ptr<compilation::historical_entry::log>&> m_OnCompilationState;

        // A compilation order is over: the resource (the root of the order) and everything its compile made - the last order of the tree ended. Said once per order,
        // with the worst outcome of the tree: this is when what the order made can be used (a font's atlas is compiled), the resource compiling alone is not.
        xdelegate::thread_safe<library_mgr&, std::uint64_t, xresource::full_guid, compilation::order_outcome> m_OnOrderDone;

        //------------------------------------------------------------------------------------------------

        using map                = xcontainer::unordered_lockless_map<library::guid,        std::unique_ptr<library_db>>;
        using map_rsc_to_library = xcontainer::unordered_lockless_map<xresource::full_guid, library::guid>;
        int                     m_ModificationCounter = 0;
        library::guid           m_ProjectGUID;
        std::wstring            m_ProjectPath;
        map                     m_mLibraryDB;
        asset_plugins_db        m_AssetPluginsDB;
        map_rsc_to_library      m_RscToLibraryMap;
        compilation::instance   m_Compilation       = {*this};
    };

    //------------------------------------------------------------------------------------------------
    //------------------------------------------------------------------------------------------------
    //------------------------------------------------------------------------------------------------

    //------------------------------------------------------------------------------------------------

    // The types a type runs after: its plugin's RunAfter, and theirs (the resources of those are made before one of this type). A plugin the groups
    // could not order (a cycle) waits for nothing here.
    inline std::vector<xresource::type_guid> RunsAfterClosure(library_mgr& LibMgr, xresource::type_guid Type) noexcept
    {
        std::vector<xresource::type_guid>        Out;
        std::vector<xresource::type_guid>        Stack{ Type };
        std::unordered_set<xresource::type_guid> Seen{ Type };
        while (!Stack.empty())
        {
            const auto T = Stack.back();
            Stack.pop_back();
            const auto* pPlugin = LibMgr.m_AssetPluginsDB.find(T);
            if (pPlugin == nullptr || pPlugin->m_RunGroupIndex < 0) continue;
            for (const auto& Before : pPlugin->m_RunAfter)
                if (Seen.insert(Before).second) { Out.push_back(Before); Stack.push_back(Before); }
        }
        return Out;
    }

    // Takes the first queued compile that can start (see xresource_editor_compile_schedule.h). The caller holds the queue's lock.
    inline bool PickReadyEntry(library_mgr& LibMgr, compilation::entry& Out, bool& bQueueEmpty) noexcept
    {
        auto& Instance = LibMgr.m_Compilation;
        return compilation::PickReady
        ( Instance.m_Queue.get(), Out, bQueueEmpty
        , [](const compilation::entry& E) { return E.m_FullGuid.m_Type; }
        , [&](xresource::type_guid Type) { return RunsAfterClosure(LibMgr, Type); }
        , [&](xresource::type_guid Type) { return Instance.IsTypeRunning(Type); }
        );
    }

    // The queue is empty: the failures that started before a type they run after had a success are tried again (see compilation::instance::m_FailedSince)
    inline void RetryFailedAfterUpstream(library_mgr& LibMgr) noexcept
    {
        auto& C = LibMgr.m_Compilation;
        std::vector<xresource::full_guid> Retry;
        {
            std::scoped_lock Lk(C.m_RunningMutex);
            for (auto It = C.m_FailedSince.begin(); It != C.m_FailedSince.end(); )
            {
                bool bUpstream = false;
                for (const auto& T : RunsAfterClosure(LibMgr, It->first.m_Type))
                    if (auto L = C.m_LastSuccess.find(T); L != C.m_LastSuccess.end() && L->second > It->second) { bUpstream = true; break; }
                if (bUpstream) { Retry.push_back(It->first); It = C.m_FailedSince.erase(It); }
                else ++It;
            }
        }
        for (const auto& G : Retry)
        {
            library::guid Lib{};
            {
                std::scoped_lock Lk(C.m_Failed.m_Mutex);
                auto F = C.m_Failed.m_Map.find(G);
                if (F == C.m_Failed.m_Map.end()) continue;      // (already tried again, or edited since)
                Lib = F->second.m_Entry.m_gLibrary;
                C.m_Failed.m_Map.erase(F);
            }
            printf("[CompileQueue] retry %016llX: it failed before a resource it is made from was compiled\n", static_cast<unsigned long long>(G.m_Instance.m_Value));
            LibMgr.RecompileResource(Lib, G);
        }
    }

    inline void CompilingThreadWorker( library_mgr& LibMgr, compilation::entry&& Entry )
    {
        auto& Compilation = LibMgr.m_Compilation;

        // Let us start counting when they are awake and when they are sleeping.
        // REAL BUG FOUND LIVE (2026-09-11): the matching decrement used to be a single plain statement
        // at the very bottom of this function, but the EARLY "if (...) return;" a few lines below
        // (getNodeInfo failing to find the resource - e.g. it was deleted/trashed between being
        // queued and being picked up by a worker) skipped straight over it, permanently leaking one
        // count. m_WorkersWorking never recovers from a leak like this: the compilation_job's own
        // "wait until all workers are done for this level" loop (OnRun(), above) waits for this exact
        // counter to reach zero, so even ONE leaked count blocks that loop from EVER proceeding again
        // - live-reproduced as two resources ("Assets\\arial.ttf") stuck showing "Waiting to Compile"
        // forever after a large Recompile All, with WorkersWorking frozen at a nonzero value for
        // 60+ seconds with zero actual compiler activity. A scope guard makes the decrement
        // unconditional - it runs on every exit path (early return, normal fall-through, or an
        // exception unwinding through here) exactly once, matching the single increment above.
        ++Compilation.m_WorkersWorking;
        struct decrement_on_exit_t { std::atomic_int& Counter; ~decrement_on_exit_t() noexcept { --Counter; } } DecrementOnExit{ Compilation.m_WorkersWorking };

        compilation::historical_entry   NewEntry;
        std::wstring                    DescriptorPath;
        const std::uint64_t             StartSeq = Compilation.SuccessSeq();      // (RetryFailedAfterUpstream)
        {
            NewEntry.m_Entry  = std::move(Entry);
            // The log was made with the order, when the resource was queued: an editor may already hold it (and may have asked for it to be cancelled)
            NewEntry.m_Log    = Compilation.FindOrder(NewEntry.m_Entry.m_Order);
            if (!NewEntry.m_Log) NewEntry.m_Log = std::make_shared<compilation::historical_entry::log>();
            {
                xcontainer::lock::scope Lk(*NewEntry.m_Log);
                NewEntry.m_Log->get().m_Result = compilation::historical_entry::result::COMPILING;
                NewEntry.m_Log->get().m_Order  = NewEntry.m_Entry.m_Order;
                NewEntry.m_Log->get().m_Begin  = std::chrono::steady_clock::now();
            }

            // The order ends with this worker, after the last notification (a requeue made below has an order of its own). While this worker runs, the virtual
            // resources it queues are in the tree of this order. A tree that was cancelled while this one waited does not start it.
            struct order_guard_t
            {
                library_mgr&                    m_Mgr;
                std::uint64_t                   m_Order;
                std::uint64_t                   m_Previous = compilation::instance::CurrentOrder();
                compilation::order_outcome      m_Outcome  = compilation::order_outcome::failed;      // the paths that leave before there is a result
                order_guard_t(library_mgr& Mgr, std::uint64_t Order) noexcept : m_Mgr(Mgr), m_Order(Order) { compilation::instance::CurrentOrder() = Order; }
                ~order_guard_t() noexcept { compilation::instance::CurrentOrder() = m_Previous; m_Mgr.FinishOrder(m_Order, m_Outcome); }
            } OrderGuard{ LibMgr, NewEntry.m_Entry.m_Order };
            if (Compilation.m_Orders.IsCancelled(NewEntry.m_Entry.m_Order)) compilation::RequestCancel(*NewEntry.m_Log);

            // The resource is marked busy (library_db::m_Busy) from the moment it is queued: the final state below frees it, this frees it on
            // the paths that leave before getting there
            struct busy_guard_t
            {
                library_mgr&            m_Mgr;
                library::guid           m_Library;
                xresource::full_guid    m_Guid;
                bool                    m_bReleased = false;
                ~busy_guard_t() noexcept { if (!m_bReleased) m_Mgr.ReleaseBusy(m_Library, m_Guid); }
            } BusyGuard{ LibMgr, NewEntry.m_Entry.m_gLibrary, NewEntry.m_Entry.m_FullGuid };

            // Change the entry state
            if ( false == LibMgr.getNodeInfo(NewEntry.m_Entry.m_gLibrary, NewEntry.m_Entry.m_FullGuid, [&](library_db::info_node& Node )
            {
                if ( static_cast<std::uint8_t>(Node.m_State)&1) Node.m_State = library_db::info_node::state::BEEN_EDITED_COMPILING;
                else                                            Node.m_State = library_db::info_node::state::COMPILING;
                Node.m_CompileStarted = std::filesystem::file_time_type::clock::now();
                Node.m_CancelledAt    = NoFileTime();

                // Set the actual string of the descriptor
                auto Skip = LibMgr.m_ProjectPath.size() + 1;
                DescriptorPath = Node.m_Path.substr(Skip, Node.m_Path.find_last_of(L'\\') - Skip);

            }))
            {
                printf("[CompileQueue] CompilingThreadWorker: getNodeInfo FAILED guid=%016llX%016llX\n"
                    , static_cast<unsigned long long>(NewEntry.m_Entry.m_FullGuid.m_Instance.m_Value)
                    , static_cast<unsigned long long>(NewEntry.m_Entry.m_FullGuid.m_Type.m_Value));
                return;
            }

            // Add the entry into the compilation list
            {
                std::scoped_lock lock(Compilation.m_Compiling.m_Mutex);
                Compilation.m_Compiling.m_List.push_back(NewEntry);
            }

            //
            // Now we can call the compiler
            //
            auto pPlugin = LibMgr.m_AssetPluginsDB.find(NewEntry.m_Entry.m_FullGuid.m_Type);

            // REAL BUG FOUND LIVE (2026-09-19): find() returns nullptr when the resource's type GUID
            // has no registered pipeline plugin (missing/failed plugin load, Script-Module-only type,
            // or a queue entry surviving past a plugin unload). The code below used to dereference
            // pPlugin unconditionally (pPlugin->m_DebugCompiler / m_ReleaseCompiler) - an access
            // violation inside CompilingThreadWorker, i.e. on a resource-compilation worker thread,
            // which matches the intermittent APPCRASH on editor start when OpenProject floods the
            // compile queue. Fail the entry cleanly instead: mark ERRORS, log, and return. The
            // m_WorkersWorking RAII guard still decrements on this path.
            if (pPlugin == nullptr)
            {
                printf("[CompileQueue] CompilingThreadWorker: NO PIPELINE PLUGIN for type=%016llX instance=%016llX - failing entry\n"
                    , static_cast<unsigned long long>(NewEntry.m_Entry.m_FullGuid.m_Type.m_Value)
                    , static_cast<unsigned long long>(NewEntry.m_Entry.m_FullGuid.m_Instance.m_Value));
                {
                    std::scoped_lock lock(Compilation.m_Compiling.m_Mutex);
                    std::erase_if(Compilation.m_Compiling.m_List, [&](auto& E) { return E.m_Entry.m_FullGuid == NewEntry.m_Entry.m_FullGuid; });
                }
                {
                    xcontainer::lock::scope lock(*NewEntry.m_Log);
                    NewEntry.m_Log->get().m_Result = compilation::historical_entry::result::FAILURE;
                    NewEntry.m_Log->get().m_Log = "[Error] no pipeline plugin registered for this resource type\n";
                }
                {
                    std::scoped_lock lock(Compilation.m_Failed.m_Mutex);
                    Compilation.m_Failed.m_Map[NewEntry.m_Entry.m_FullGuid] = NewEntry;
                }
                {
                    std::scoped_lock lock(Compilation.m_Historical.m_Mutex);
                    Compilation.m_Historical.m_List.emplace_back(NewEntry);
                }
                LibMgr.getNodeInfo(NewEntry.m_Entry.m_gLibrary, NewEntry.m_Entry.m_FullGuid, [&](library_db::info_node& Node)
                {
                    if (static_cast<std::uint8_t>(Node.m_State) & 1) Node.m_State = library_db::info_node::state::BEEN_EDITED_ERRORS;
                    else                                             Node.m_State = library_db::info_node::state::ERRORS;
                });
                LibMgr.m_OnCompilationState.NotifyAll(LibMgr, NewEntry.m_Entry.m_gLibrary, NewEntry.m_Entry.m_FullGuid, NewEntry.m_Log);
                return;
            }

            // Make sure the path for the compiler is clean for the command line
            std::wstring CommandLine            = {};
            bool         OutputToConsole        = {};
            int          MaxHistoricalEntries   = {};
            {
                std::wstring        CompilerPath = {};
                std::scoped_lock    lk(Compilation.m_Settings.m_Mutex);

                OutputToConsole         = Compilation.m_Settings.m_bOutputToConsole;
                MaxHistoricalEntries    = Compilation.m_Settings.m_MaxHistoricalEntries;

                if (Compilation.m_Settings.m_bUseDebugCompiler)
                {
                    if ( pPlugin->m_DebugCompiler.empty() == false ) CompilerPath = std::format(L"{}\\{}", LibMgr.m_ProjectPath, pPlugin->m_DebugCompiler );
                    else
                    {
                        if (pPlugin->m_ReleaseCompiler.empty() == false) 
                        {
                            printf("ERROR: user requested the debug compiler but we have not path for it... will try the release compiler\n");
                            CompilerPath = std::format(L"{}\\{}", LibMgr.m_ProjectPath, pPlugin->m_ReleaseCompiler);
                        }
                        else
                        {
                            printf("ERROR: Both the release compiler and debug compiler has not paths\n");
                        }
                    }
                }
                else if (pPlugin->m_ReleaseCompiler.empty() == false)
                {
                    CompilerPath = std::format(L"{}\\{}", LibMgr.m_ProjectPath, pPlugin->m_ReleaseCompiler);
                }
                else
                {
                    if (pPlugin->m_DebugCompiler.empty() == false)
                    {
                        printf("ERROR: user requested the release compiler but we have not path for it... will try the debug compiler\n");
                        CompilerPath = std::format(L"{}\\{}", LibMgr.m_ProjectPath, pPlugin->m_DebugCompiler);
                    }
                    else
                    {
                        printf("ERROR: Both the release compiler and debug compiler has not paths\n");
                    }
                }

                if (CompilerPath.empty() == false)
                {
                    std::filesystem::path p(std::move(CompilerPath));
                    CompilerPath = p.lexically_normal().wstring();

                    // Linux: the native build of the compiler (see CompilerExecutablePath); Windows: unchanged
                    CompilerPath = CompilerExecutablePath(CompilerPath);
                }

                // The threads of this compile: the cores shared by the compiles running (this one too) and queued, never fewer than 8 - a lone
                // compile gets every core, a full build 8 each. Measured 2026-10-31, 27 texture compiles at once on 28 cores: 1 thread each
                // 840-877 s, 4 each 215 s, 8 each 133 s, 28 each 180-196 s (too few starves the big compiles left at the end of a batch -
                // a compile cannot grow its threads once started; too many costs a little)
                const int nCores   = std::max(1, static_cast<int>(std::thread::hardware_concurrency()));
                int       nBusy    = Compilation.m_Dispatched.load();
                {
                    xcontainer::lock::scope Lk(std::as_const(Compilation.m_Queue));
                    for (const auto& Level : Compilation.m_Queue.get()) nBusy += static_cast<int>(Level.m_Deque.size());
                }
                const int nThreads = std::max(std::min(8, nCores), nCores / std::max(1, nBusy));

                // Generate the command line
                CommandLine = std::format(LR"("{}" -PROJECT "{}" -OPTIMIZATION {} -DEBUG {} -THREADS {} -DESCRIPTOR "{}" -OUTPUT "{}\Cache\Resources\Platforms\WINDOWS")"
                    , CompilerPath
                    , LibMgr.m_ProjectPath
                    , LibMgr.m_Compilation.m_Settings.getOptimizationLevelString()
                    , LibMgr.m_Compilation.m_Settings.getDebugLevelString()
                    , nThreads
                    , DescriptorPath
                    , LibMgr.m_ProjectPath
                );
            }

            //
            // Start the actual compilation
            //
            {
                LibMgr.m_OnCompilationState.NotifyAll(LibMgr, NewEntry.m_Entry.m_gLibrary, NewEntry.m_Entry.m_FullGuid, NewEntry.m_Log );

                // Run the actual compiler (skip if we never resolved a compiler path - empty
                // CommandLine would otherwise spawn a broken process / crash in path parsing).
                try
                {
                    if (CommandLine.empty())
                    {
                        xcontainer::lock::scope lock(*NewEntry.m_Log);
                        NewEntry.m_Log->get().m_Result = compilation::historical_entry::result::FAILURE;
                        NewEntry.m_Log->get().m_Log = "[Error] no compiler path configured for this plugin\n";
                    }
                    else
                    {
                        constexpr std::wstring_view Root = L"Descriptors\\";
                        std::wstring_view           Sub  = DescriptorPath;
                        if (Sub.starts_with(Root)) Sub.remove_prefix(Root.size());
                        if (Sub.ends_with(L".desc")) Sub.remove_suffix(5);
                        const auto      Mark = compilation::UnfinishedMark(LibMgr.m_ProjectPath, Sub);
                        std::error_code MarkEc;
                        std::filesystem::create_directories(Mark.parent_path(), MarkEc);
                        { std::ofstream(Mark) << "its compile has not succeeded\n"; }

                        compilation::RunCommandLine
                        ( CommandLine
                        , *NewEntry.m_Log
                        , Compilation.m_Settings.m_bOutputToConsole
                        );

                        compilation::historical_entry::result Ended;
                        { xcontainer::lock::scope lock(*NewEntry.m_Log); Ended = NewEntry.m_Log->get().m_Result; }
                        if (Ended != compilation::historical_entry::result::FAILURE && Ended != compilation::historical_entry::result::CANCELLED) std::filesystem::remove(Mark, MarkEc);
                    }
                }
                catch (const std::exception& e)
                {
                    // The compiler could not be started (the pipe, CreateProcess): a failure of the compile, in its log and its problems
                    std::cerr << "Error: " << e.what() << "\n" << xstrtool::To(CommandLine) << std::endl;
                    xcontainer::lock::scope lock(*NewEntry.m_Log);
                    NewEntry.m_Log->get().m_Result = compilation::historical_entry::result::FAILURE;
                    NewEntry.m_Log->get().m_Log   += std::format("\n[Error] The compiler could not be run: {})\n", e.what());
                }

                //
                // Put it in the final lists
                //

                // Remove our entry from the list and add it into the history
                {
                    std::scoped_lock lock(Compilation.m_Compiling.m_Mutex);
                    std::erase_if(Compilation.m_Compiling.m_List, [&](auto& E) { return E.m_Entry.m_FullGuid == NewEntry.m_Entry.m_FullGuid; });
                }

                // Let's collect the result of our entry...
                compilation::historical_entry::result Result;
                {
                    xcontainer::lock::scope lock( *NewEntry.m_Log );
                    Result = NewEntry.m_Log->get().m_Result;
                    if (Result == compilation::historical_entry::result::FAILURE ) NewEntry.m_Log->get().m_Log = xstrtool::To(CommandLine) + "\n==============================\n" + NewEntry.m_Log->get().m_Log;
                }

                // A compile that uses a virtual resource of another owner fails (the dependencies are in the log of the resource)
                if (Result != compilation::historical_entry::result::FAILURE && Result != compilation::historical_entry::result::CANCELLED)
                {
                    constexpr std::wstring_view Root = L"Descriptors\\";
                    std::wstring_view           Sub  = DescriptorPath;
                    if (Sub.starts_with(Root)) Sub.remove_prefix(Root.size());
                    if (Sub.ends_with(L".desc")) Sub.remove_suffix(5);
                    const auto Message = LibMgr.CheckVirtualDependencies(NewEntry.m_Entry.m_gLibrary, NewEntry.m_Entry.m_FullGuid
                        , std::format(L"{}/Cache/Resources/Logs/{}.log/dependencies.txt", LibMgr.m_ProjectPath, Sub));
                    if (!Message.empty())
                    {
                        xcontainer::lock::scope lock(*NewEntry.m_Log);
                        NewEntry.m_Log->get().m_Result = Result = compilation::historical_entry::result::FAILURE;
                        NewEntry.m_Log->get().m_Log    = xstrtool::To(CommandLine) + "\n==============================\n" + NewEntry.m_Log->get().m_Log + "\n" + Message;
                    }
                }

                { xcontainer::lock::scope Lk(*NewEntry.m_Log); NewEntry.m_Log->get().m_End = std::chrono::steady_clock::now(); }
                OrderGuard.m_Outcome = Result == compilation::historical_entry::result::FAILURE   ? compilation::order_outcome::failed
                                     : Result == compilation::historical_entry::result::CANCELLED ? compilation::order_outcome::cancelled
                                     :                                                              compilation::order_outcome::success;

                // Added to the failure list if we failed
                if (Result == compilation::historical_entry::result::FAILURE )
                {
                    std::scoped_lock lock(Compilation.m_Failed.m_Mutex);
                    Compilation.m_Failed.m_Map[NewEntry.m_Entry.m_FullGuid] = NewEntry;
                }
                if (Result == compilation::historical_entry::result::FAILURE) Compilation.NoteFailure(NewEntry.m_Entry.m_FullGuid, StartSeq);
                else if (Result != compilation::historical_entry::result::CANCELLED) Compilation.NoteSuccess(NewEntry.m_Entry.m_FullGuid.m_Type);

                // move the NewEntry into the historical list
                {
                    std::scoped_lock lock(Compilation.m_Historical.m_Mutex);
                    Compilation.m_Historical.m_List.emplace_back(NewEntry);

                    if( Compilation.m_Historical.m_List.size() >= static_cast<std::size_t>(MaxHistoricalEntries+50))
                    {
                        Compilation.m_Historical.m_List.erase(Compilation.m_Historical.m_List.begin(), Compilation.m_Historical.m_List.begin() + 50);
                    }
                }

                //
                // Finally let us update our node_info state
                //
                // Virtual resources to cascade-compile (see the comment further below, at the point
                // this used to be populated AND processed in one place) - collected here as plain data,
                // NOT processed here, because processing means calling process_info_job::LoadInfo(),
                // which itself calls FindAsReadOnlyOrCreate/FindAsWriteOrCreate on m_InfoByTypeDataBase -
                // the SAME container this whole block is already nested three FindAsReadOnly/FindAsWrite
                // callbacks deep into. Re-entering it from inside an active callback corrupted the map
                // (a real access violation, reproduced repeatedly, resolved via dbghelp to STL <memory>
                // internals) - almost certainly because a lockless_map's "lockless" guarantee assumes
                // callbacks don't recursively touch the same map, so a nested insert (e.g. a virtual
                // Texture descriptor being registered for the first time) could rehash/resize the table
                // while the outer callback's own reference into it is still logically in use. Collecting
                // into a plain local vector here and running LoadInfo() only after every nested callback
                // below has fully returned avoids the re-entrancy entirely.
                struct virtual_cascade_entry
                {
                    std::wstring          m_LibraryPath;
                    std::wstring          m_InfoPath;
                    std::wstring          m_ResourcePath;
                    std::wstring          m_RelativePath;
                    int                   m_Group;              // the run group of its type: the order of the chain
                };
                std::vector<virtual_cascade_entry> VirtualCascadeList;
                std::vector<xresource::full_guid>  VirtualChainList;       // the virtual resources of the same owner, when a virtual one ends (the next of the chain)

                if (LibMgr.m_mLibraryDB.FindAsReadOnly( NewEntry.m_Entry.m_gLibrary, [&]( const std::unique_ptr<library_db>& LibraryDB )
                {
                    if (LibraryDB->m_InfoByTypeDataBase.FindAsReadOnly(NewEntry.m_Entry.m_FullGuid.m_Type, [&]( const std::unique_ptr<library_db::info_db>& InfoDB )
                    {
                        if ( InfoDB->m_InfoDataBase.FindAsWrite(NewEntry.m_Entry.m_FullGuid.m_Instance, [&](library_db::info_node& Node )
                        {
                            // Cancelled: not compiled, as a failure is (it is not up to date), without being one in the list of failures
                            const bool bNotCompiled = Result == compilation::historical_entry::result::FAILURE || Result == compilation::historical_entry::result::CANCELLED;
                            if (static_cast<std::uint8_t>(Node.m_State) & 1) Node.m_State = bNotCompiled ? library_db::info_node::state::BEEN_EDITED_ERRORS : library_db::info_node::state::BEEN_EDITED;
                            else                                             Node.m_State = bNotCompiled ? library_db::info_node::state::ERRORS : library_db::info_node::state::IDLE;

                            // Free: its virtual resources (and the next ones of the chain) queue from here on. A queue below puts the mark back.
                            LibraryDB->ReleaseBusy(Node.m_Info.m_Guid);
                            BusyGuard.m_bReleased = true;

                            if (!bNotCompiled)
                            {
                                // Update the basic dates
                                // Get the relative path of the resource from the descriptor ("Type\XX\YY\GUID.desc"): every descriptor, the
                                // ones of virtual resources too, is under Library.m_UserDescriptorPath
                                std::error_code     Ec                  = {};
                                std::wstring_view   PathView            = Node.m_Path;
                                std::wstring_view   DescRoot            = LibraryDB->m_Library.m_UserDescriptorPath;
                                std::wstring_view   DescFolder          = PathView.substr(DescRoot.length() + 1, PathView.find_last_of(L'\\') - DescRoot.length() - 1); // "Type\XX\YY\GUID.desc"
                                constexpr std::wstring_view DescSuffix  = L".desc";
                                auto                ResourceSubPath     = DescFolder.ends_with(DescSuffix) ? DescFolder.substr(0, DescFolder.length() - DescSuffix.length()) : DescFolder;
                                const std::wstring  ResourcePath        = std::format(L"{}\\Cache//Resources\\Platforms\\WINDOWS\\{}", LibMgr.m_ProjectPath, ResourceSubPath);
                                const std::wstring  DescriptorPath      = std::wstring{ Node.m_Path.substr(0, Node.m_Path.find_last_of(L'\\') + 1) } + L"Descriptor.txt";
                                const std::wstring  DependencyPath      = std::format(L"{}/Cache/Resources/Logs/{}.log/dependencies.txt", LibMgr.m_ProjectPath, ResourceSubPath);
                                const bool          bInfoFileExists     = std::filesystem::exists(Node.m_Path, Ec) ? !Ec : false;

                                Node.m_bHasDescriptor       = std::filesystem::exists(DescriptorPath, Ec) ? !Ec : false;
                                Node.m_bHasResource         = std::filesystem::exists(ResourcePath, Ec) ? !Ec : false;
                                Node.m_bHasDependencies     = Node.m_bHasResource && std::filesystem::exists(DependencyPath, Ec) ? !Ec : false;
                                Node.m_DescriptorTime       = Node.m_bHasDescriptor ? std::filesystem::last_write_time(DescriptorPath) : NoFileTime();
                                Node.m_InfoTime             = bInfoFileExists ? std::filesystem::last_write_time(Node.m_Path) : NoFileTime();
                                Node.m_ResourceTime         = Node.m_bHasResource ? std::filesystem::last_write_time(ResourcePath) : NoFileTime();

                                //TODO: Update the dependencies of the info just in case they have changed....
                                if (Node.m_bHasDependencies)
                                {
                                    xproperty::settings::context        Context;
                                    xresource_pipeline::dependencies    Dependencies;

                                    if (auto Err = Dependencies.Serialize(true, DependencyPath, Context); Err)
                                    {
                                        //std::lock_guard Lk(m_lErrors);
                                        //m_lErrors.get().push_back(std::format(L"Fail to read the dependency file [{}] with error[{}]", DependencyPath.data(), strXstr(Err.getCode().m_pString).c_str()));
                                        //bDependencyExists = false;
                                        Node.m_bHasDependencies = false;
                                    }
                                    else
                                    {
                                        // Check to see if there is entries in our dependency list that we no longer care about
                                        for (auto& E : Node.m_Dependencies.m_Assets)
                                        {
                                            // Do we still have this old dependency? If not we need to remove it!
                                            if (std::ranges::none_of(Dependencies.m_Assets, [&](const std::wstring& N) { return AssetPathKey(N) == AssetPathKey(E); }))
                                            {
                                                // We no longer has this dependency
                                                bool bRemoveEntry = false;
                                                if( false == LibraryDB->m_AssetDataBase.FindAsWrite( AssetPathKey(E), [&](library_db::asset& Asset)
                                                {
                                                    // Remove our reference
                                                    for ( auto& G : Asset.m_lChildLinks )
                                                    {
                                                        if ( G == Node.m_Info.m_Guid )
                                                        {
                                                            // Remove Entry Here
                                                            Asset.m_lChildLinks.erase(Asset.m_lChildLinks.begin() + static_cast<int>(&G - Asset.m_lChildLinks.data() ));
                                                            break;
                                                        }
                                                    }

                                                    // if there are not more entries we should delete ours
                                                    if (Asset.m_lChildLinks.empty())
                                                    {
                                                        bRemoveEntry = true;
                                                    }
                                                }))
                                                {
                                                    // we should always find our entry...
                                                    assert(false);
                                                }

                                                if (bRemoveEntry)
                                                {
                                                    //NOTE: There is a race condition here... From the moment we removed our entry someone else could have added a new one...
                                                    LibraryDB->m_AssetDataBase.FindForDelete(AssetPathKey(E), [&](library_db::asset&){} );
                                                }
                                            }
                                            else
                                            {
                                                // We still have the same asset
                                                int a = 0;
                                            }
                                        }

                                        // See if there are new dependencies that we now care about...
                                        for (auto& E : Dependencies.m_Assets)
                                        {
                                            // Is this a new dependency for us?
                                            if (std::ranges::none_of(Node.m_Dependencies.m_Assets, [&](const std::wstring& O) { return AssetPathKey(O) == AssetPathKey(E); }))
                                            {
                                                LibraryDB->m_AssetDataBase.FindAsWriteOrCreate
                                                ( AssetPathKey(E)
                                                , [&](library_db::asset& Asset)
                                                {
                                                    Asset.m_Path          = ResolveAssetPath(LibraryDB->m_Library.m_Path, E);     // the file as it is on disk (AssetPathKey, ResolveAssetPath)
                                                    std::error_code DependencyEc;                                  // a compiler that listed a file that is not there must not end the editor
                                                    Asset.m_LastWriteTime = std::filesystem::last_write_time( std::format( L"{}//{}", LibraryDB->m_Library.m_Path, Asset.m_Path), DependencyEc );
                                                }
                                                , [&](library_db::asset& Asset)
                                                {
                                                    Asset.m_lChildLinks.push_back(Node.m_Info.m_Guid);
                                                }
                                                );
                                            }
                                            else
                                            {
                                                // We still have this asset
                                                int a = 0;
                                            }
                                        }

                                        //TODO: We should check more types of dependencies...

                                        // The virtual resources nothing lists any more after this compile (removed below, outside these callbacks)
                                        for (auto& G : LibraryDB->UpdateVirtualRefs(Node.m_Dependencies.m_VirtualResources, Dependencies.m_VirtualResources, LibraryDB->RootOwner(Node.m_Info.m_Guid)))
                                            (void)G;        // a virtual resource nothing lists any more stays with its edits: it is not compiled (library_db::IsBlockedVirtual)

                                        // Set the new dependencies
                                        Node.m_Dependencies = std::move(Dependencies);

                                        // A file it depends on that changed while it compiled (Bistro's 30 min compile: its materials' templates were written meanwhile) was
                                        // registered only now, after the change: nothing cascaded, and it kept what it read at the start (no Material Instances, C90). Its
                                        // time is taken here, so the check below compiles it again. (Not the files in its own log folder: those it writes itself)
                                        const std::wstring OwnLog = AssetPathKey(std::format(L"Cache/Resources/Logs/{}.log/", ResourceSubPath));
                                        for (const auto& E : Node.m_Dependencies.m_Assets)
                                        {
                                            if (AssetPathKey(E).starts_with(OwnLog)) continue;
                                            std::error_code TimeEc;
                                            const auto T = std::filesystem::last_write_time(std::format(L"{}/{}", LibraryDB->m_Library.m_Path, ResolveAssetPath(LibraryDB->m_Library.m_Path, E)), TimeEc);
                                            if (!TimeEc && T > Node.m_CompileStarted) Node.m_NewestDependencyTime = std::max(Node.m_NewestDependencyTime, T);
                                        }
                                    }
                                }

                                //
                                // Cascade-compile any virtual resources this compile emitted (e.g. a font
                                // resource emitting a virtual Texture atlas). Without this, a virtual
                                // resource's own compiled binary never gets produced until the next full
                                // ProcessInfos scan (app restart) - so loading the parent resource right
                                // after compiling it would try to load a texture that was never compiled.
                                // Only COLLECTED here - see VirtualCascadeList's own comment above for why
                                // process_info_job::LoadInfo() can't safely run from inside this callback.
                                //
                                for (auto& VirtualGuid : Node.m_Dependencies.m_VirtualResources)
                                {
                                    if (auto pVPlugin = LibMgr.m_AssetPluginsDB.find(VirtualGuid.m_Type); pVPlugin)
                                    {
                                        const auto          Value        = VirtualGuid.m_Instance.m_Value;
                                        const std::wstring  TypeNameW    = xstrtool::To(pVPlugin->m_TypeName);
                                        const std::wstring  RelativePath = std::format(L"\\{}\\{:02X}\\{:02X}\\{:X}", TypeNameW, Value & 0xFF, (Value >> 8) & 0xFF, Value);

                                        VirtualCascadeList.push_back(virtual_cascade_entry
                                        { .m_LibraryPath   = LibraryDB->m_Library.m_Path
                                        , .m_InfoPath      = std::format(L"{}{}.desc\\info.txt", LibraryDB->m_Library.m_UserDescriptorPath, RelativePath)
                                        , .m_ResourcePath  = std::format(L"{}{}", LibraryDB->m_Library.m_ResourcePath, RelativePath)
                                        , .m_RelativePath  = RelativePath
                                        , .m_Group         = pVPlugin->m_RunGroupIndex
                                        });
                                    }
                                }

                                // A virtual resource that ends lets the next ones of its owner's chain go (the ones the order of the chain held back)
                                if (library_db::IsVirtual(Node))
                                    for (auto& G : LibraryDB->VirtualsOf(LibraryDB->RootOwner(Node.m_Info.m_Guid)))
                                        if (G != Node.m_Info.m_Guid) VirtualChainList.push_back(G);

                                //
                                // Check and see if this entry needs to be recompile for some reason... (forced when something it is made from changed while it compiled:
                                // its output is newer than that change, so the times alone would call it up to date)
                                //
                                if ( LibraryDB->AddToCompilationQueueIfNeeded(*InfoDB, Node, Node.m_NewestDependencyTime > Node.m_CompileStarted) == false )
                                {
                                    LibMgr.m_OnCompilationState.NotifyAll( LibMgr, LibraryDB->m_Library.m_GUID, Node.m_Info.m_Guid, NewEntry.m_Log);
                                }
                            }
                            else
                            {
                                // Fail to compile... nonetheless is the end of the compilation process...
                                LibraryDB->RetryFailedIfInputsChanged(Node);

                                // A failure ends it too: the virtual resources that waited for it (its own, or the next ones of its owner's chain) may go now -
                                // the chain queues them "when the owner ends" (virtual_chain). Only a success asked them: a skin compiled twice, the second
                                // failed, and its package, held back while the skin was busy, was never queued (test_skin_import, 2026-12-10)
                                if (Result == compilation::historical_entry::result::FAILURE)
                                    for (auto& G : LibraryDB->VirtualsOf(LibraryDB->RootOwner(Node.m_Info.m_Guid)))
                                        if (G != Node.m_Info.m_Guid) VirtualChainList.push_back(G);
                                LibMgr.m_OnCompilationState.NotifyAll(LibMgr, LibraryDB->m_Library.m_GUID, Node.m_Info.m_Guid, NewEntry.m_Log);
                            }
                        }))
                        {
                            //TODO: ERROR unable to find the library
                        }
                    }))
                    {
                        //TODO: ERROR unable to find the library
                    }
                }))
                {
                    //TODO: ERROR unable to find the library
                }

                // Now that we are outside every nested FindAsReadOnly/FindAsWrite callback on
                // m_mLibraryDB/m_InfoByTypeDataBase, it's safe to actually register+enqueue whatever
                // virtual resources were collected above - see VirtualCascadeList's own comment for why
                // this can't happen any earlier.
                // The virtual resources of this one go right after it, in the order of the chain (the run group of their type)
                std::ranges::stable_sort(VirtualCascadeList, {}, &virtual_cascade_entry::m_Group);
                for (auto& E : VirtualCascadeList)
                {
                    LibMgr.m_mLibraryDB.FindAsReadOnly(NewEntry.m_Entry.m_gLibrary, [&](const std::unique_ptr<library_db>& LibraryDB)
                    {
                        process_info_job VirtualJob;
                        VirtualJob.setup(LibMgr, *LibraryDB, xproperty::settings::context{});
                        if (auto Err = VirtualJob.LoadInfo(E.m_LibraryPath, E.m_InfoPath, E.m_ResourcePath, E.m_RelativePath); Err)
                        {
                            Err.clear();
                        }
                    });
                }

                const bool bEndedInFailure = Result == compilation::historical_entry::result::FAILURE;

                // The next virtual resources of the chain: they are loaded already, only whether they need a compile (and may go now) is asked
                for (auto& G : VirtualChainList)
                {
                    LibMgr.m_mLibraryDB.FindAsReadOnly(NewEntry.m_Entry.m_gLibrary, [&](const std::unique_ptr<library_db>& LibraryDB)
                    {
                        LibraryDB->m_InfoByTypeDataBase.FindAsReadOnly(G.m_Type, [&](const std::unique_ptr<library_db::info_db>& InfoDB)
                        {
                            InfoDB->m_InfoDataBase.FindAsWrite(G.m_Instance, [&](library_db::info_node& Node)
                            {
                                // After a failure, one that failed as well goes again only when something it is made from changed: two that cannot compile (their pictures are
                                // not on this PC) queued each other without end (2026-12-29, 38 textures of one model, 12 compilers busy as long as the editor was open)
                                const bool bFailed = Node.m_State == library_db::info_node::state::ERRORS || Node.m_State == library_db::info_node::state::BEEN_EDITED_ERRORS;
                                if (bEndedInFailure && bFailed && !LibraryDB->m_Chain.IsForceWaiting(G) && !LibraryDB->InputsChangedSinceCompile(Node)) return;
                                LibraryDB->AddToCompilationQueueIfNeeded(*InfoDB, Node);
                            });
                        });
                    });
                }
            }
        }
        // DecrementOnExit's own destructor says good bye to the worker now, unconditionally.
    }

    //------------------------------------------------------------------------------------------------

    int library_db::getQueueIndexFromType(xresource::type_guid Type) const
    {
        if ( auto pPlugin = m_CompilationInstance.m_LibraryMgr.m_AssetPluginsDB.find(Type); pPlugin)
            return pPlugin->m_RunGroupIndex;

        assert(false);
        return 0;
    }

    bool library_db::HasNoCompiler(xresource::type_guid Type) const
    {
        if (auto pPlugin = m_CompilationInstance.m_LibraryMgr.m_AssetPluginsDB.find(Type); pPlugin)
            return pPlugin->m_DebugCompiler.empty() && pPlugin->m_ReleaseCompiler.empty();
        // Missing plugin (failed Plugin.config load, orphan descriptor type, etc.): treat as
        // descriptor-only so AddToCompilationQueueIfNeeded never calls getQueueIndexFromType
        // and asserts. Prefer fixing registration; this is the safe fallback.
        return true;
    }

    inline std::filesystem::file_time_type library_db::CompilerTime(xresource::type_guid Type) const
    {
        auto& LibMgr  = m_CompilationInstance.m_LibraryMgr;
        auto  pPlugin = LibMgr.m_AssetPluginsDB.find(Type);
        if (pPlugin == nullptr) return NoFileTime();

        bool bDebug = false;
        {
            auto& Settings = m_CompilationInstance.m_Settings;
            std::scoped_lock lk(Settings.m_Mutex);
            bDebug = Settings.m_bUseDebugCompiler;
        }

        // The same choice as CompilingThreadWorker: the configuration asked for, the other one when only that one is configured
        const std::wstring& Wanted = bDebug ? pPlugin->m_DebugCompiler   : pPlugin->m_ReleaseCompiler;
        const std::wstring& Other  = bDebug ? pPlugin->m_ReleaseCompiler : pPlugin->m_DebugCompiler;
        const std::wstring& Path   = Wanted.empty() ? Other : Wanted;
        if (Path.empty()) return NoFileTime();

        const std::filesystem::path Full = std::filesystem::path(std::format(L"{}\\{}", LibMgr.m_ProjectPath, Path)).lexically_normal();
        std::error_code             Ec;
        const auto                  Time = std::filesystem::last_write_time(CompilerExecutablePath(Full.wstring()), Ec);
        return Ec ? NoFileTime() : Time;
    }


    //------------------------------------------------------------------------------------------------
    //------------------------------------------------------------------------------------------------
    //------------------------------------------------------------------------------------------------

    inline library_mgr g_LibMgr;
}

#endif