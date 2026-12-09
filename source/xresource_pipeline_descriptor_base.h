#pragma once
#include <filesystem>
#include <thread>
#include <chrono>

namespace xresource_pipeline::descriptor
{
    struct base : xproperty::base
    {
        virtual void SetupFromSource( std::string_view FileName ) = 0;
        virtual void Validate       ( std::vector<std::string>& Errors ) const noexcept = 0;
        virtual void SetupNew       ( void ) noexcept {}        // a descriptor the user just made (not read): the defaults a new resource gets that one from before them, read without the field, must not

        // The most descriptive name this descriptor can give its resource (the name of the file it imports); empty when it has none yet. An editor uses it to name a
        // resource whose name is still the default.
        virtual std::string SuggestedName( void ) const noexcept { return {}; }
        static std::string NameOfFile( std::wstring_view Path ) noexcept
        {
            const auto U8 = std::filesystem::path(Path).stem().u8string();
            return std::string(U8.begin(), U8.end());
        }

        virtual xerr Serialize( bool isReading, std::wstring_view FileName, xproperty::settings::context& Context ) noexcept
        {
            // A write goes to <file>.writing and replaces the file only once it is complete: a crash in the middle of it (an assert in a
            // field's write) used to leave the descriptor cut off, and the resource lost (2026-12-08, a VisualScript truncated to 5 lines)
            if (!isReading)
            {
                const std::wstring Temp = std::wstring(FileName) + L".writing";
                if (auto Err = SerializeStream(false, Temp, Context); Err) { std::error_code Ec; std::filesystem::remove(Temp, Ec); return Err; }
                // (Windows refuses the replace while anyone reads the old file - the asset scan, a watcher, the indexer: their opens do not share
                // delete; the in-place write it replaced never waited for them. The editor exited on the first refusal of a skin's info.txt during
                // the scan: test_skin_import cold, 2026-12-09) - retried for up to 2 s
                std::error_code Ec;
                for (int i = 0; i < 100; ++i) { std::filesystem::rename(Temp, FileName, Ec); if (!Ec) break; std::this_thread::sleep_for(std::chrono::milliseconds(20)); }
                if (Ec) { std::filesystem::remove(Temp, Ec); return xerr::create_f<xerr::default_states, "the descriptor could not replace its file">(); }
                return {};
            }
            return SerializeStream(true, FileName, Context);
        }

        xerr SerializeStream( bool isReading, std::wstring_view FileName, xproperty::settings::context& Context ) noexcept
        {
            xtextfile::stream Stream;
            if (auto Err = Stream.Open(isReading, FileName, xtextfile::file_type::TEXT); Err)
                return Err;

            if (auto Err = m_Version.SerializeVersion(Stream); Err)
                return Err;

            if ( auto Err = xproperty::sprop::serializer::Stream<xproperty::settings::atomic_types_tuple>(Stream, *this, Context); Err)
                return Err;

            return {};
        }

        version     m_Version{};
    };
}