#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

#include "cata_catch.h"
#include "filesystem.h"
#include "flexbuffer_cache.h"

namespace
{
struct cache_test_folder {
    std::filesystem::path root = std::filesystem::temp_directory_path() /
                                 std::filesystem::u8path( "cata_flexbuffer_cache_test" );
    std::filesystem::path cache_dir = root / std::filesystem::u8path( "cache" );
    std::filesystem::path source = root / std::filesystem::u8path( "source.json" );

    cache_test_folder() {
        std::error_code ec;
        std::filesystem::remove_all( root, ec );
        REQUIRE( assure_dir_exist( cache_dir ) );
        std::ofstream out( source );
        out << R"({ "id": "test" })";
    }

    ~cache_test_folder() {
        std::error_code ec;
        std::filesystem::remove_all( root, ec );
    }

    void load_source() const {
        flexbuffer_cache cache( cache_dir, root );
        REQUIRE( cache.parse_and_cache( source.lexically_normal(), 0 ) != nullptr );
    }

    int count_files_with_suffix( const std::string &suffix ) const {
        int count = 0;
        for( const std::filesystem::directory_entry &entry :
             std::filesystem::recursive_directory_iterator( cache_dir ) ) {
            const std::string name = entry.path().filename().string();
            if( name.size() >= suffix.size() &&
                name.compare( name.size() - suffix.size(), suffix.size(), suffix ) == 0 ) {
                count++;
            }
        }
        return count;
    }

    void plant_orphan() const {
        std::ofstream orphan( cache_dir / std::filesystem::u8path( "source.json.123.fb.456.tmp" ),
                              std::ofstream::binary );
        orphan << "partial";
    }
};
} // namespace

TEST_CASE( "flexbuffer_cache_save_creates_one_cache_file", "[flexbuffer_cache]" )
{
    cache_test_folder folder;
    folder.load_source();
    CHECK( folder.count_files_with_suffix( ".fb" ) == 1 );
}

TEST_CASE( "flexbuffer_cache_save_leaves_no_temp_files", "[flexbuffer_cache]" )
{
    cache_test_folder folder;
    folder.load_source();
    CHECK( folder.count_files_with_suffix( ".tmp" ) == 0 );
}

TEST_CASE( "flexbuffer_cache_open_removes_orphaned_temp_files", "[flexbuffer_cache]" )
{
    cache_test_folder folder;
    folder.plant_orphan();
    REQUIRE( folder.count_files_with_suffix( ".tmp" ) == 1 );
    folder.load_source();
    CHECK( folder.count_files_with_suffix( ".tmp" ) == 0 );
}

TEST_CASE( "flexbuffer_cache_reload_reuses_existing_cache_file", "[flexbuffer_cache]" )
{
    cache_test_folder folder;
    folder.load_source();
    folder.load_source();
    CHECK( folder.count_files_with_suffix( ".fb" ) == 1 );
}
