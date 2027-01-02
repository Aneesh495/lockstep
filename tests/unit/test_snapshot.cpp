#include <cstdlib>
#include <iterator>
#include "lockstep/common/crc32c.hpp"
#include "lockstep/common/endian.hpp"
#include "lockstep/persistence/snapshot.hpp"

#define TEST_ASSERT(cond)                                                                       \
    do {                                                                                        \
        if (!(cond)) {                                                                          \
            std::cerr << "Assertion failed: " << #cond << " at " << __FILE__ << ":" << __LINE__ \
                      << "\n";                                                                  \
            std::abort();                                                                       \
        }                                                                                       \
    } while (0)
#include <filesystem>
#include <fstream>
#include <iostream>

namespace {

void testSnapshotEmptyEngine() {
    std::string path = "/tmp/lockstep_unit_empty.snap";
    std::filesystem::remove(path);

    lockstep::MatchingEngine::Config config;
    lockstep::InstrumentConfig instr;
    instr.id = 1;
    instr.minPrice = 10;
    instr.maxPrice = 100;
    instr.tickSize = 1;
    instr.maxOrdersPerLevel = 100;
    instr.maxPriceLevels = 100;
    config.instruments.push_back(instr);

    lockstep::MatchingEngine engine(config);
    lockstep::RiskEngine risk;

    // Write snapshot of initial engine state
    lockstep::SnapshotWriter writer(path);
    TEST_ASSERT(writer.write(engine, risk));

    // Read back
    lockstep::MatchingEngine restored(config);
    lockstep::RiskEngine restoredRisk;
    lockstep::SnapshotReader reader(path);
    TEST_ASSERT(reader.read(restored, restoredRisk));

    TEST_ASSERT(restored.currentCommandSeq() == engine.currentCommandSeq());
    TEST_ASSERT(restored.currentEventSeq() == engine.currentEventSeq());
    TEST_ASSERT(restored.computeStateDigest() == engine.computeStateDigest());
    TEST_ASSERT(restoredRisk.computeDigest() == risk.computeDigest());

    std::filesystem::remove(path);
    std::cout << "  [PASS] Snapshot empty engine\n";
}

void testSnapshotNonExistentFile() {
    lockstep::MatchingEngine::Config config;
    lockstep::MatchingEngine engine(config);
    lockstep::RiskEngine risk;

    lockstep::SnapshotReader reader("/tmp/does_not_exist_98234.snap");
    TEST_ASSERT(!reader.read(engine, risk));
    TEST_ASSERT(!reader.error().empty());
    std::cout << "  [PASS] Snapshot non-existent file handling\n";
}

void testSnapshotReconstructsPerInstrumentExposure() {
    using namespace lockstep;
    const std::string path = "/tmp/lockstep_unit_instrument_risk.snap";
    std::filesystem::remove(path);
    MatchingEngine::Config config;
    InstrumentConfig a;
    a.id = 1;
    a.minPrice = 100;
    a.maxPrice = 200;
    a.maxOrdersPerLevel = 10;
    a.maxPriceLevels = 101;
    InstrumentConfig b = a;
    b.id = 2;
    config.instruments = {a, b};
    MatchingEngine engine(config);
    RiskEngine risk;
    RiskLimits limits;
    limits.clientId = 1;
    limits.maxPosition = 100;
    limits.maxOpenQuantity = 150;
    risk.setClientLimits(1, limits);
    Order order;
    order.clientId = 1;
    order.orderId = 1;
    order.instrumentId = 1;
    order.side = Side::Buy;
    order.price = 150;
    order.quantity = 90;
    TEST_ASSERT(engine.newOrder(order).success);
    risk.reserveOrder(1, 1, Side::Buy, 150, 90);
    SnapshotWriter writer(path);
    TEST_ASSERT(writer.write(engine, risk));
    MatchingEngine restored(config);
    RiskEngine restoredRisk;
    SnapshotReader reader(path);
    TEST_ASSERT(reader.read(restored, restoredRisk));
    auto unrelated = restoredRisk.checkNewOrder(1, 2, Side::Buy, 150, 50, b);
    auto same = restoredRisk.checkNewOrder(1, 1, Side::Buy, 150, 11, a);
    auto aggregate = restoredRisk.checkNewOrder(1, 2, Side::Buy, 150, 61, b);
    std::cout << "Restored per-instrument position checks: " << unrelated.first << " " << same.first
              << " " << aggregate.first << std::endl;
    TEST_ASSERT(unrelated.first && !same.first && !aggregate.first);
    TEST_ASSERT(restoredRisk.computeDigest() == risk.computeDigest());
    std::filesystem::remove(path);
}

void testInstrumentBoundDigest() {
    using namespace lockstep;
    MatchingEngine::Config cfg;
    InstrumentConfig a;
    a.id = 1;
    a.minPrice = 100;
    a.maxPrice = 200;
    a.tickSize = 1;
    a.maxOrdersPerLevel = 10;
    a.maxPriceLevels = 101;
    InstrumentConfig b = a;
    b.id = 2;
    cfg.instruments = {a, b};
    MatchingEngine left(cfg), right(cfg);
    RiskEngine risk;
    RiskLimits limits;
    limits.clientId = 1;
    limits.maxPosition = 100;
    limits.maxOpenQuantity = 150;
    risk.setClientLimits(1, limits);
    Order o;
    o.clientId = 1;
    o.orderId = 7;
    o.instrumentId = 1;
    o.side = Side::Buy;
    o.price = 150;
    o.quantity = 12;
    TEST_ASSERT(left.newOrder(o).success);
    risk.reserveOrder(1, 1, Side::Buy, 150, 12);
    o.instrumentId = 2;
    TEST_ASSERT(right.newOrder(o).success);
    TEST_ASSERT(left.currentCommandSeq() == right.currentCommandSeq());
    TEST_ASSERT(left.currentEventSeq() == right.currentEventSeq());
    TEST_ASSERT(left.computeLegacyStateDigestV2() == right.computeLegacyStateDigestV2());
    TEST_ASSERT(left.computeStateDigest() != right.computeStateDigest());

    MatchingEngine::Config reverse = cfg;
    reverse.instruments = {b, a};
    MatchingEngine reordered(reverse);
    o.instrumentId = 1;
    TEST_ASSERT(reordered.newOrder(o).success);
    TEST_ASSERT(reordered.computeStateDigest() == left.computeStateDigest());

    // Exact 404 bytes from the old v2 executable, before the digest
    // correction. Frozen from the native regression fixture, including CRC.
    const std::string legacy =
        "534e41500200000000000000000000000000000000000002000000000000000100000000"
        "000000010000000200000001000000010000000000000000000000000000000000000000"
        "00000001000000000000006400000000000000c800000000000000010000000a00000065"
        "0000000000000001ffffffff00000002000000000000006400000000000000c800000000"
        "000000010000000a000000650000000000000001ffffffff000000010000000100000000"
        "00000007000001000000000000000000000000960000000c000000000000000000000000"
        "00000000000000010000000000000000000000000000000000000001000000010000000c"
        "000000000000000000000708000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000ffffffff"
        "000003e80000009600000000000000000000000000000000000000000000000000000000"
        "000000000000000000000064000000000000000000000000e213ca5d5050ee7685f9ff16"
        "2ffe04668d2967fe";
    const std::string path = "/tmp/lockstep_instrument_digest.snap";
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        for (std::size_t i = 0; i < legacy.size(); i += 2) {
            const auto byte = std::stoul(legacy.substr(i, 2), nullptr, 16);
            out.put(static_cast<char>(byte));
        }
        TEST_ASSERT(out.good());
    }
    MatchingEngine restored(cfg);
    RiskEngine restoredRisk;
    SnapshotReader reader(path);
    TEST_ASSERT(reader.read(restored, restoredRisk));
    TEST_ASSERT(restored.computeLegacyStateDigestV2() == 16290586779257466486ULL);
    TEST_ASSERT(restored.computeStateDigest() == left.computeStateDigest());
    TEST_ASSERT(restored.getBook(1)->orderCount() == 1);
    TEST_ASSERT(restored.getBook(2)->orderCount() == 0);
    TEST_ASSERT(restoredRisk.computeDigest() == risk.computeDigest());

    SnapshotWriter writer(path);
    TEST_ASSERT(writer.write(restored, restoredRisk));
    {
        std::ifstream input(path, std::ios::binary);
        input.seekg(4);
        TEST_ASSERT(input.get() == 4);
    }
    MatchingEngine modern(reverse);
    RiskEngine modernRisk;
    SnapshotReader modernReader(path);
    TEST_ASSERT(modernReader.read(modern, modernRisk));
    TEST_ASSERT(modern.computeStateDigest() == left.computeStateDigest());
    std::filesystem::remove(path);
}

void testSnapshotBindsPersistedOrderMetadata() {
    using namespace lockstep;
    const std::string path = "/tmp/lockstep_order_metadata_digest.snap";
    MatchingEngine::Config cfg;
    InstrumentConfig instr;
    instr.id = 1;
    instr.minPrice = 100;
    instr.maxPrice = 200;
    instr.tickSize = 1;
    instr.maxOrdersPerLevel = 10;
    instr.maxPriceLevels = 101;
    cfg.instruments = {instr};
    MatchingEngine engine(cfg);
    RiskEngine risk;
    RiskLimits limits;
    limits.clientId = 1;
    limits.maxPosition = 100;
    risk.setClientLimits(1, limits);
    engine.clock().set(100);
    Order order;
    order.clientId = 1;
    order.orderId = 7;
    order.instrumentId = 1;
    order.side = Side::Buy;
    order.price = 150;
    order.quantity = 12;
    order.clientSeq = 77;
    TEST_ASSERT(engine.newOrder(order).success);
    risk.reserveOrder(1, 1, Side::Buy, 150, 12);
    SnapshotWriter writer(path);
    TEST_ASSERT(writer.write(engine, risk));
    std::vector<std::uint8_t> original;
    {
        std::ifstream in(path, std::ios::binary);
        original.assign(std::istreambuf_iterator<char>(in), {});
    }
    TEST_ASSERT(original.size() > 192);
    constexpr std::size_t orderOffset = 72 + 48;
    // These fields are serialized authoritative metadata, not pool links.
    // Recompute the outer file CRC to isolate the independent state digest.
    constexpr std::size_t fields[] = {8, orderOffset + 40, orderOffset + 48,
                                      orderOffset + 56, orderOffset + 64};
    for (const auto field : fields) {
        auto changed = original;
        changed[field + 7] ^= 1;
        const auto crc = Crc32C::compute(changed.data(), changed.size() - 4);
        ByteWriter footer(changed.data() + changed.size() - 4, 4);
        footer.writeU32(crc);
        {
            std::ofstream out(path, std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char*>(changed.data()),
                      static_cast<std::streamsize>(changed.size()));
            TEST_ASSERT(out.good());
        }
        MatchingEngine restored(cfg);
        RiskEngine restoredRisk;
        SnapshotReader reader(path);
        const auto accepted = reader.read(restored, restoredRisk);
        std::cout << "Persisted engine metadata offset " << field << " accepted: " << accepted
                  << std::endl;
        TEST_ASSERT(!accepted);
        TEST_ASSERT(restored.totalOrderCount() == 0);
        TEST_ASSERT(reader.error().find("digest mismatch") != std::string::npos);
    }
    // The v4 byte layout is unchanged. Construct a v3-compatible record
    // with its original matching digest and verify old-format read support.
    auto legacyV3 = original;
    legacyV3[4] = 3;
    ByteWriter oldFooter(legacyV3.data() + legacyV3.size() - 20, 20);
    oldFooter.writeU64(engine.computeStateDigest());
    oldFooter.writeU64(risk.computeDigest());
    oldFooter.writeU32(Crc32C::compute(legacyV3.data(), legacyV3.size() - 4));
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(legacyV3.data()),
                  static_cast<std::streamsize>(legacyV3.size()));
        TEST_ASSERT(out.good());
    }
    MatchingEngine compatible(cfg);
    RiskEngine compatibleRisk;
    SnapshotReader oldReader(path);
    TEST_ASSERT(oldReader.read(compatible, compatibleRisk));
    TEST_ASSERT(compatible.computeSnapshotDigestV4() == engine.computeSnapshotDigestV4());
    TEST_ASSERT(compatible.clock().now() == 100);
    std::filesystem::remove(path);
}

}  // namespace

int runSnapshotTests() {
    testSnapshotEmptyEngine();
    testSnapshotNonExistentFile();
    testSnapshotReconstructsPerInstrumentExposure();
    testInstrumentBoundDigest();
    testSnapshotBindsPersistedOrderMetadata();
    return 0;
}
