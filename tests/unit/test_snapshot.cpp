#include <cstdlib>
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
#include <iostream>
#include <fstream>
#include <iomanip>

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
    a.id=1; a.minPrice=100; a.maxPrice=200; a.tickSize=1;
    a.maxOrdersPerLevel=10; a.maxPriceLevels=101;
    InstrumentConfig b=a; b.id=2;
    cfg.instruments={a,b};
    MatchingEngine left(cfg), right(cfg);
    RiskEngine risk;
    RiskLimits limits;
    limits.clientId=1; limits.maxPosition=100; limits.maxOpenQuantity=150;
    risk.setClientLimits(1,limits);
    Order o; o.clientId=1; o.orderId=7; o.instrumentId=1;
    o.side=Side::Buy; o.price=150; o.quantity=12;
    TEST_ASSERT(left.newOrder(o).success);
    risk.reserveOrder(1,1,Side::Buy,150,12);
    o.instrumentId=2;
    TEST_ASSERT(right.newOrder(o).success);
    TEST_ASSERT(left.currentCommandSeq()==right.currentCommandSeq());
    TEST_ASSERT(left.currentEventSeq()==right.currentEventSeq());
    const std::string path="/tmp/lockstep_instrument_digest_v2.snap";
    SnapshotWriter writer(path);
    TEST_ASSERT(writer.write(left,risk));
    // Capture a real old-format fixture from the old executable before the
    // digest assertion, not from a new writer pretending to be legacy.
    std::ifstream input(path,std::ios::binary);
    TEST_ASSERT(input.good());
    std::cout << "SNAPSHOT_FIXTURE_HEX=" << std::hex << std::setfill('0');
    for (char c; input.get(c);) std::cout << std::setw(2) << static_cast<unsigned>(static_cast<unsigned char>(c));
    std::cout << std::dec << std::endl;
    std::filesystem::remove(path);
    std::cout << "Cross-instrument digests " << left.computeStateDigest() << " " << right.computeStateDigest() << std::endl;
    TEST_ASSERT(left.computeStateDigest()!=right.computeStateDigest());
}

}  // namespace

int runSnapshotTests() {
    testSnapshotEmptyEngine();
    testSnapshotNonExistentFile();
    testSnapshotReconstructsPerInstrumentExposure();
    testInstrumentBoundDigest();
    return 0;
}
