#include "crdt/crdt_heads.hpp"
#include <gtest/gtest.h>
#include <storage/rocksdb/rocksdb.hpp>
#include "outcome/outcome.hpp"
#include <testutil/outcome.hpp>
#include <testutil/literals.hpp>
#include <testutil/remove_all.hpp>
#include <boost/filesystem.hpp>
#include <boost/algorithm/hex.hpp>
#include <libp2p/multi/multihash.hpp>

namespace sgns::crdt
{
    using libp2p::multi::HashType;
    using libp2p::multi::Multihash;
    using sgns::base::Buffer;
    using sgns::storage::rocksdb;
    namespace fs = boost::filesystem;

    TEST( CrdtHeadsTest, TestHeadsAdd )
    {
        const std::string strNamespace = "/namespace";
        const auto        hKey         = HierarchicalKey( strNamespace );
        const uint64_t    height1      = 10;
        const uint64_t    height2      = 11;

        const CID cid1 = CID( CID::Version::V1,
                              CID::Multicodec::SHA2_256,
                              Multihash::create( HashType::sha256, "0123456789ABCDEF0123456789ABCDEF"_unhex ).value() );

        const CID cid2 = CID( CID::Version::V1,
                              CID::Multicodec::SHA2_256,
                              Multihash::create( HashType::sha256, "1123456789ABCDEF0123456789ABCDEF"_unhex ).value() );

        // Remove leftover database
        std::string databasePath = "supergenius_crdt_heads_test_set_value_add";
        test::removeAllWithRetry( databasePath );

        // Create new database
        rocksdb::Options options;
        options.create_if_missing = true; // intentionally

        auto dataStoreResult = rocksdb::create( databasePath, options );
        auto dataStore       = dataStoreResult.value();

        // Create CrdtHead
        CrdtHeads crdtHeads( dataStore, hKey );

        auto cid1ToStringResult = cid1.toString();
        auto hkeyTest           = hKey.ChildString( "topic" ).ChildString( cid1ToStringResult.value() );

        EXPECT_OUTCOME_TRUE( hKeyCID, crdtHeads.GetKey( "topic", cid1 ) );
        EXPECT_TRUE( hKeyCID == hkeyTest );

        auto cid2ToStringResult = cid2.toString();
        EXPECT_STRNE( cid1ToStringResult.value().c_str(), cid2ToStringResult.value().c_str() );

        // Test Add cid function
        EXPECT_OUTCOME_TRUE_1( crdtHeads.Add( cid1, height1, "topic" ) );

        // Test if cis is head
        EXPECT_EQ( crdtHeads.IsHead( cid1, "topic" ), true );
        EXPECT_EQ( crdtHeads.IsHead( cid2, "topic" ), false );

        // Check cid height
        EXPECT_OUTCOME_EQ( crdtHeads.GetHeadHeight( cid1, "topic" ), height1 );
        EXPECT_OUTCOME_EQ( crdtHeads.GetHeadHeight( cid2, "topic" ), 0 );

        EXPECT_OUTCOME_EQ( crdtHeads.GetLength(), 1 );

        // Add same cid again, should remain the same length
        EXPECT_OUTCOME_TRUE_1( crdtHeads.Add( cid1, height1, "topic" ) );
        EXPECT_OUTCOME_EQ( crdtHeads.GetLength(), 1 );

        // Add more cid
        EXPECT_OUTCOME_TRUE_1( crdtHeads.Add( cid2, height2, "topic" ) );
        EXPECT_OUTCOME_EQ( crdtHeads.GetLength(), 2 );

        // Test getting heads
        auto getListResult = crdtHeads.GetList();
        EXPECT_OUTCOME_TRUE_1( getListResult );

        auto [head_map, maxHeight] = getListResult.value();
        uint64_t heads_size        = 0;
        for ( const auto &[topic_name, cid_set] : head_map )
        {
            heads_size += cid_set.size();
        }

        EXPECT_TRUE( heads_size == 2 );
        EXPECT_TRUE( maxHeight == height2 );
    }

    TEST( CrdtHeadsTest, TestHeadsReplace )
    {
        const std::string strNamespace = "/namespace";
        const auto        hKey         = HierarchicalKey( strNamespace );
        const uint64_t    height1      = 10;
        const uint64_t    height2      = 11;

        const CID cid1 = CID( CID::Version::V1,
                              CID::Multicodec::SHA2_256,
                              Multihash::create( HashType::sha256, "0123456789ABCDEF0123456789ABCDEF"_unhex ).value() );

        const CID cid2 = CID( CID::Version::V1,
                              CID::Multicodec::SHA2_256,
                              Multihash::create( HashType::sha256, "1123456789ABCDEF0123456789ABCDEF"_unhex ).value() );

        const CID cid3 = CID( CID::Version::V1,
                              CID::Multicodec::SHA2_256,
                              Multihash::create( HashType::sha256, "2123456789ABCDEF0123456789ABCDEF"_unhex ).value() );

        // Remove leftover database
        std::string databasePath = "supergenius_crdt_heads_test_set_value_replace";
        test::removeAllWithRetry( databasePath );

        // Create new database
        rocksdb::Options options;
        options.create_if_missing = true; // intentionally

        auto dataStoreResult = rocksdb::create( databasePath, options );
        auto dataStore       = dataStoreResult.value();

        // Create CrdtHead
        CrdtHeads crdtHeads( dataStore, hKey );
        auto      addResult1 = crdtHeads.Add( cid1, height1, "topic" );
        auto      addResult2 = crdtHeads.Add( cid2, height2, "topic" );

        EXPECT_OUTCOME_EQ( crdtHeads.GetLength(), 2 );
        EXPECT_OUTCOME_TRUE_1( crdtHeads.Replace( cid2, cid3, height2, "topic" ) );
        EXPECT_EQ( crdtHeads.IsHead( cid2, "topic" ), false );
        EXPECT_EQ( crdtHeads.IsHead( cid3, "topic" ), true );
        EXPECT_OUTCOME_EQ( crdtHeads.GetHeadHeight( cid3, "topic" ), height2 );
        EXPECT_OUTCOME_EQ( crdtHeads.GetLength(), 2 );

        EXPECT_OUTCOME_TRUE_1( crdtHeads.Replace( cid3, cid3, height1, "topic" ) );
        EXPECT_OUTCOME_EQ( crdtHeads.GetHeadHeight( cid3, "topic" ), height1 );
        EXPECT_OUTCOME_EQ( crdtHeads.GetLength(), 2 );

        // Test getting heads
        auto getListResult = crdtHeads.GetList();
        EXPECT_OUTCOME_TRUE_1( getListResult );

        auto [head_map, maxHeight] = getListResult.value();
        uint64_t heads_size        = 0;
        for ( const auto &[topic_name, cid_set] : head_map )
        {
            heads_size += cid_set.size();
        }

        EXPECT_TRUE( heads_size == 2 );
        EXPECT_TRUE( maxHeight == height1 );
    }

    TEST( CrdtHeadsTest, TestHeadsReloadRestoresNestedTopics )
    {
        const std::string strNamespace = "/namespace";
        const auto        hKey         = HierarchicalKey( strNamespace );
        const uint64_t    height1      = 10;
        const uint64_t    height2      = 11;

        // A topic is free to span several key segments: downstream stores
        // replicate on names such as "gcs/membership/replication".
        const std::string flatTopic   = "topic";
        const std::string nestedTopic = "nested/restart/topic";

        const CID cid1 = CID( CID::Version::V1,
                              CID::Multicodec::SHA2_256,
                              Multihash::create( HashType::sha256, "0123456789ABCDEF0123456789ABCDEF"_unhex ).value() );

        const CID cid2 = CID( CID::Version::V1,
                              CID::Multicodec::SHA2_256,
                              Multihash::create( HashType::sha256, "1123456789ABCDEF0123456789ABCDEF"_unhex ).value() );

        // Remove leftover database
        std::string databasePath = "supergenius_crdt_heads_test_reload_nested_topics";
        test::removeAllWithRetry( databasePath );

        // Create new database
        rocksdb::Options options;
        options.create_if_missing = true; // intentionally

        {
            auto dataStoreResult = rocksdb::create( databasePath, options );
            auto dataStore       = dataStoreResult.value();

            CrdtHeads crdtHeads( dataStore, hKey );
            EXPECT_OUTCOME_TRUE_1( crdtHeads.Add( cid1, height1, flatTopic ) );
            EXPECT_OUTCOME_TRUE_1( crdtHeads.Add( cid2, height2, nestedTopic ) );
        }

        // Reopen the same datastore: the constructor primes its cache from storage.
        auto      reopenResult = rocksdb::create( databasePath, options );
        auto      dataStore    = reopenResult.value();
        CrdtHeads reopened( dataStore, hKey );

        EXPECT_EQ( reopened.IsHead( cid1, flatTopic ), true );
        EXPECT_OUTCOME_EQ( reopened.GetHeadHeight( cid1, flatTopic ), height1 );

        EXPECT_EQ( reopened.IsHead( cid2, nestedTopic ), true );
        EXPECT_OUTCOME_EQ( reopened.GetHeadHeight( cid2, nestedTopic ), height2 );

        // Whole, never as one of its prefixes. These two hold whether the
        // head reloaded or was dropped, so they only guard against a reader
        // that splits too early; the checks above pin the reload itself.
        EXPECT_EQ( reopened.IsHead( cid2, "nested" ), false );
        EXPECT_EQ( reopened.IsHead( cid2, "nested/restart" ), false );

        EXPECT_OUTCOME_EQ( reopened.GetLength(), 2 );
    }
}
