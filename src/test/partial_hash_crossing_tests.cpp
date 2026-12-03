// Copyright (c) 2026 The Open TBC developers
// Distributed under the Open TBC software license, see the accompanying file LICENSE.

#include "test/test_bitcoin.h"

#include "config.h"
#include "consensus/validation.h"
#include "mining/assembler.h"
#include "mining/candidates.h"
#include "mining/journal.h"
#include "pow.h"
#include "rpc/server.h"
#include "ui_interface.h"
#include "validation.h"
#include "validationinterface.h"

#include <boost/lexical_cast.hpp>
#include <boost/signals2/connection.hpp>
#include <boost/test/unit_test.hpp>
#include <boost/uuid/uuid_io.hpp>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <future>
#include <thread>
#ifdef WIN32
#include <process.h>
#else
#include <cerrno>
#include <spawn.h>
#include <sys/wait.h>
extern char** environ;
#endif

namespace {
using mining::CJournalChangeSet;
using mining::JournalUpdateReason;

struct CrossingSetup : TestChain100Setup {
    const CScript payout = CScript() << OP_TRUE;
    const CFeeRate oldRate = mempool.GetBlockMinTxFee();
    const bool addedStandalone = gArgs.SoftSetBoolArg("-standalone", true);
    bool handlerCalled{false};
    bool latchedAtAbort{false};
    bool errorAtAbort{false};
    bool discardedAtAbort{false};
    std::string failure;
    ScopedPartialHashFatalAbortHookForTesting stop{
        [this](CValidationState& state, const char* why, bool confirmed) {
            handlerCalled = true;
            latchedAtAbort = IsPartialHashCrossingFatal();
            errorAtAbort = state.IsError();
            discardedAtAbort = confirmed;
            failure = why;
        }};

    ~CrossingSetup() {
        mempool.Clear();
        mempool.SetBlockMinTxFee(oldRate);
        testConfig.ResetPartialHashCanonicalSizeHeight();
        ResetPartialHashCrossingFatalForTesting();
        if (addedStandalone) {
            gArgs.ClearArg("-standalone");
        }
    }

    void armCrossing() {
        BOOST_REQUIRE(testConfig.SetPartialHashCanonicalSizeHeight(chainActive.Height() + 2));
    }

    std::shared_ptr<const CBlock> emptyBlock(const CScript& coinbaseScript) {
        CBlockIndex* prev = nullptr;
        auto tmpl = mining::g_miningFactory->GetAssembler()->CreateNewBlock(coinbaseScript, prev);
        BOOST_REQUIRE(tmpl);
        auto block = tmpl->GetBlockRef();
        BOOST_REQUIRE_EQUAL(block->vtx.size(), 1U);
        unsigned extraNonce = 0;
        IncrementExtraNonce(block.get(), prev, extraNonce);
        while (!CheckProofOfWork(block->GetHash(), block->nBits, testConfig)) {
            ++block->nNonce;
        }
        return block;
    }

    void accept(const std::shared_ptr<const CBlock>& block) {
        bool isNew = false;
        auto activation = ProcessNewBlockWithAsyncBestChainActivation(
            task::CCancellationSource::Make()->GetToken(), testConfig, block, true, &isNew);
        BOOST_REQUIRE(activation);
        BOOST_REQUIRE(isNew);
    }

    bool activate(CValidationState& state, const mining::CJournalChangeSetPtr& changes) {
        return ActivateBestChain(task::CCancellationSource::Make()->GetToken(), testConfig, state, changes);
    }

    void requireFailure(const CValidationState& state, const char* reason) const {
        BOOST_CHECK(handlerCalled);
        BOOST_CHECK(latchedAtAbort);
        BOOST_CHECK(errorAtAbort);
        BOOST_CHECK(discardedAtAbort);
        BOOST_CHECK(state.IsError());
        BOOST_CHECK_EQUAL(state.GetRejectReason(), reason);
        BOOST_CHECK_EQUAL(failure, reason);
        BOOST_CHECK(IsPartialHashCrossingFatal());
    }

    // Supply legitimate funding without depending on wallet scripts or signatures.
    CTransactionRef fund() {
        return CreateAndProcessBlock({}, payout).vtx.front();
    }

    CTransactionRef spend(const CTransaction& prev, const CScript& lockingScript, Amount fee) {
        CMutableTransaction tx;
        tx.vin.emplace_back(prev.GetId(), 0);
        tx.vout.emplace_back(prev.vout[0].nValue - fee, lockingScript);
        return MakeTransactionRef(tx);
    }

    void insert(const CTransactionRef& tx, Amount fee) {
        TestMemPoolEntryHelper entry;
        mempool.AddUnchecked(tx->GetId(), entry.Fee(fee).FromTx(*tx, &mempool), nullptr);
    }

    void insertMissingInput() {
        CMutableTransaction missing;
        missing.vin.emplace_back(TxId{InsecureRand256()}, 0);
        missing.vout.emplace_back(Amount{1000}, payout);
        insert(MakeTransactionRef(missing), Amount{1000});
    }

    CTransactionRef insertBadChild(const CTransaction& funding, CTransactionRef& parent) {
        CScript lockingScript;
        lockingScript << OP_0 << OP_0 << std::vector<uint8_t>{0} << OP_PARTIAL_HASH;
        parent = spend(funding, lockingScript, Amount{0});
        auto child = spend(*parent, payout, Amount{10000});
        insert(parent, Amount{0});
        insert(child, Amount{10000});
        return child;
    }

    UniValue rpc(const std::string& method) {
        JSONRPCRequest request;
        request.strMethod = method;
        request.params = UniValue(UniValue::VARR);
        BOOST_REQUIRE(tableRPC[method]);
        return tableRPC[method]->call(testConfig, request);
    }
};

bool miningDisabledRpc(const UniValue& err) {
    return find_value(err, "message").get_str() == PARTIAL_HASH_MINING_DISABLED &&
           find_value(err, "code").get_int() == RPC_INTERNAL_ERROR;
}

// Allow a test to pause getblocktemplate at its real -standalone lookup,
// after its initial fatal check and before it releases cs_main for long polling.
struct LongPollArgsBarrier : ArgsManager {
    static CCriticalSection& mutex() {
        return gArgs.*(&LongPollArgsBarrier::cs_args);
    }
};
} // namespace

BOOST_FIXTURE_TEST_SUITE(partial_hash_crossing_tests, CrossingSetup)

BOOST_AUTO_TEST_CASE(cpfp_and_candidate_at_activation) {
    const auto funding = fund();
    const auto otherFunding = fund();
    armCrossing();
    auto frontier = emptyBlock(payout);
    accept(frontier);
    mempool.SetBlockMinTxFee(CFeeRate(Amount{1000}));
    CTransactionRef parent;
    const auto child = insertBadChild(*funding, parent);
    const auto good = spend(*otherFunding, payout, Amount{10000});
    insert(good, Amount{10000});
    const auto journalBefore = mempool.getJournalBuilder().getCurrentJournal();
    BOOST_REQUIRE(journalBefore->checkTxnExists(parent->GetId()));
    BOOST_REQUIRE(journalBefore->checkTxnExists(child->GetId()));
    {
        LOCK(cs_main);
        CBlockIndex* prev = nullptr;
        auto before = mining::g_miningFactory->GetAssembler()->CreateNewBlock(payout, prev);
        BOOST_REQUIRE(before);
        const auto block = before->GetBlockRef();
        BOOST_REQUIRE_EQUAL(block->vtx.size(), 4U);
        CValidationState oldRules;
        BOOST_REQUIRE_MESSAGE(TestBlockValidity(testConfig, oldRules, *block, prev,
                                                BlockValidationOptions{false, false, true}),
                              oldRules.GetRejectReason());
    }

    // Even a throwing success diagnostic cannot turn a completed publish into a failure.
    bool logged = false;
    ScopedPartialHashPublicationActionsForTesting diagnostic({{}, [&logged] {
        logged = true;
        throw std::runtime_error("test diagnostic");
    }});
    auto changes = mempool.getJournalBuilder().getNewChangeSet(JournalUpdateReason::NEW_BLOCK);
    CValidationState state;
    BOOST_REQUIRE(activate(state, changes));
    BOOST_REQUIRE(state.IsValid());
    BOOST_CHECK(logged);
    BOOST_CHECK(!IsPartialHashCrossingFatal());
    BOOST_CHECK(!handlerCalled);
    const auto journalAfter = mempool.getJournalBuilder().getCurrentJournal();
    BOOST_CHECK(mempool.Exists(parent->GetId()));
    BOOST_CHECK(!mempool.Exists(child->GetId()));
    BOOST_CHECK(!journalAfter->checkTxnExists(parent->GetId()));
    BOOST_CHECK(!journalAfter->checkTxnExists(child->GetId()));
    BOOST_CHECK(journalAfter->checkTxnExists(good->GetId()));

    const auto id = boost::lexical_cast<MiningCandidateId>(rpc("getminingcandidate")["id"].get_str());
    const auto candidate = mining::CMiningFactory::GetCandidateManager().Get(id);
    BOOST_REQUIRE(candidate);
    const auto block = candidate->GetBlock();
    BOOST_REQUIRE(block);
    BOOST_REQUIRE_EQUAL(block->hashPrevBlock.GetHex(), frontier->GetHash().GetHex());
    BOOST_REQUIRE_EQUAL(block->vtx.size(), 2U);
    BOOST_CHECK(block->vtx[1]->GetId() == good->GetId());
}

BOOST_AUTO_TEST_CASE(missing_input_closes_mining) {
    armCrossing();
    accept(emptyBlock(payout));
    insertMissingInput(); // CheckMempool would assert if the failure path fell through.
    CValidationState state;
    auto changes = mempool.getJournalBuilder().getNewChangeSet(JournalUpdateReason::NEW_BLOCK);
    BOOST_REQUIRE(!activate(state, changes));
    requireFailure(state, "canonical-partial-hash-cleanup-incomplete");
    BOOST_CHECK(changes->getChangeSet().empty());
    CBlockIndex* prev = nullptr;
    BOOST_CHECK_EXCEPTION(mining::g_miningFactory->GetAssembler()->CreateNewBlock(payout, prev),
                          std::runtime_error, [](const auto& e) {
                              return std::string(e.what()) == PARTIAL_HASH_MINING_DISABLED;
                          });
    BOOST_CHECK_EXCEPTION(rpc("getblocktemplate"), UniValue, miningDisabledRpc);
    BOOST_CHECK_EXCEPTION(rpc("getminingcandidate"), UniValue, miningDisabledRpc);
    LOCK(cs_main);
    CValidationState precheck;
    BOOST_CHECK(!TestBlockValidity(testConfig, precheck, CBlock{}, nullptr));
    BOOST_CHECK(precheck.IsError());
    BOOST_CHECK_EQUAL(precheck.GetRejectReason(), PARTIAL_HASH_MINING_DISABLED);
}

BOOST_AUTO_TEST_CASE(view_mismatch_is_distinct_from_an_incomplete_scan) {
    armCrossing();
    const auto frontier = emptyBlock(payout);
    accept(frontier);
    boost::signals2::scoped_connection slot(GetMainSignals().BlockConnected2.connect(
        [](const CBlockIndex*, const std::vector<CTransactionRef>&) {
            pcoinsTip->SetBestBlock(uint256S("abcd"));
        }));
    auto changes = mempool.getJournalBuilder().getNewChangeSet(JournalUpdateReason::NEW_BLOCK);
    CValidationState state;
    BOOST_CHECK(!activate(state, changes));
    requireFailure(state, "canonical-partial-hash-view-mismatch");
    pcoinsTip->SetBestBlock(frontier->GetHash());
}

BOOST_AUTO_TEST_CASE(longpoll_rechecks_fatal_after_relocking) {
    armCrossing();
    accept(emptyBlock(payout));
    insertMissingInput();
    auto changes = mempool.getJournalBuilder().getNewChangeSet(JournalUpdateReason::NEW_BLOCK);
    BOOST_REQUIRE(!IsPartialHashCrossingFatal());
    struct ScopedRunningRPC {
        const bool started = !IsRPCRunning();
        ScopedRunningRPC() { if (started) StartRPC(); }
        ~ScopedRunningRPC() { if (started) { InterruptRPC(); StopRPC(); } }
    } runningRPC;
    JSONRPCRequest request;
    request.strMethod = "getblocktemplate";
    UniValue options(UniValue::VOBJ);
    // csBestBlock controls the waiting window. An already outdated hash avoids
    // a real-time timeout even if the activation being tested fails unexpectedly.
    options.pushKV("longpollid", std::string(65, '0'));
    request.params = UniValue(UniValue::VARR);
    request.params.push_back(options);
    std::future<bool> pending;
    boost::unique_lock<boost::mutex> waitPoint(csBestBlock);
    std::unique_lock argsLock(LongPollArgsBarrier::mutex());
    pending = std::async(std::launch::async, [&] {
        try {
            tableRPC["getblocktemplate"]->call(testConfig, request);
            return false;
        } catch (const UniValue& err) {
            return miningDisabledRpc(err);
        }
    });
    bool rpcHoldsMain = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < deadline) {
        if (!cs_main.try_lock()) {
            rpcHoldsMain = true;
            break;
        }
        cs_main.unlock();
        std::this_thread::yield();
    }
    argsLock.unlock();
    // The waiting RPC can next release cs_main only at its long-poll wait point.
    // Hold csBestBlock until activation has finished, avoiding a timed wait.
    CValidationState state;
    const bool activated = activate(state, changes);
    waitPoint.unlock();
    const bool rejected = pending.get();
    BOOST_CHECK(rpcHoldsMain);
    BOOST_CHECK(!activated);
    requireFailure(state, "canonical-partial-hash-cleanup-incomplete");
    BOOST_CHECK(rejected);
}

BOOST_AUTO_TEST_CASE(removal_signal_exception_latches) {
    const auto funding = fund();
    armCrossing();
    accept(emptyBlock(payout));
    CTransactionRef parent;
    const auto child = insertBadChild(*funding, parent);
    bool threw = false;
    boost::signals2::scoped_connection slot(mempool.NotifyEntryRemoved.connect(
        [&](CTransactionRef removed, MemPoolRemovalReason reason) {
            if (reason == MemPoolRemovalReason::REORG && removed->GetId() == child->GetId()) {
                threw = true;
                throw std::runtime_error("test removal listener");
            }
        }));
    auto changes = mempool.getJournalBuilder().getNewChangeSet(JournalUpdateReason::NEW_BLOCK);
    CValidationState state;
    BOOST_CHECK(!activate(state, changes));
    BOOST_CHECK(threw);
    requireFailure(state, "canonical-partial-hash-cleanup-failed");
}

BOOST_AUTO_TEST_CASE(journal_publication_failure_discards_pending_operations) {
    const auto funding = fund();
    armCrossing();
    accept(emptyBlock(payout));
    CTransactionRef parent;
    const auto child = insertBadChild(*funding, parent);
    bool removalPending = false;
    ScopedPartialHashPublicationActionsForTesting publisher({[&](CJournalChangeSet& changes) {
        removalPending = changes.checkTxnRemoved(child->GetId());
        throw std::runtime_error("test journal publication");
    }, {}});
    auto changes = mempool.getJournalBuilder().getNewChangeSet(JournalUpdateReason::NEW_BLOCK);
    CValidationState state;
    BOOST_CHECK(!activate(state, changes));
    BOOST_CHECK(removalPending);
    requireFailure(state, "canonical-partial-hash-cleanup-failed");
    BOOST_CHECK(changes->getChangeSet().empty());
    BOOST_CHECK(!mempool.Exists(child->GetId())); // Clearing the batch cannot roll back the pool.
}

BOOST_AUTO_TEST_CASE(invalidate_block_propagates_nested_crossing_failure) {
    armCrossing();
    const auto a = emptyBlock(payout);
    const auto b = emptyBlock(CScript() << OP_2);
    BOOST_REQUIRE(a->GetHash() != b->GetHash());
    BOOST_REQUIRE(ProcessNewBlock(testConfig, a, true, nullptr));
    accept(b);
    boost::signals2::scoped_connection slot(GetMainSignals().BlockConnected2.connect(
        [&](const CBlockIndex* tip, const std::vector<CTransactionRef>&) {
            if (tip->GetBlockHash() == b->GetHash()) {
                insertMissingInput();
            }
        }));
    LOCK(cs_main);
    CValidationState state;
    BOOST_REQUIRE(!InvalidateBlock(testConfig, state, mapBlockIndex.at(a->GetHash())));
    requireFailure(state, "canonical-partial-hash-cleanup-incomplete");
    BOOST_CHECK(chainActive.Tip()->GetBlockHash() == b->GetHash());
}

BOOST_AUTO_TEST_CASE(production_abort_in_child_process) {
    const auto& master = boost::unit_test::framework::master_test_suite();
    if (master.argc == 3 && std::string(master.argv[1]) == "crossing-abort-proof") {
        const char* proofFile = master.argv[2];
        // The real Boost test stub calls std::exit() from inside activation.
        // A normal return or an exception must disarm the exit proof first.
        static const char* armedProof = nullptr;
        ScopedPartialHashFatalAbortHookForTesting production({});
        armCrossing();
        accept(emptyBlock(payout));
        insertMissingInput();
        auto changes = mempool.getJournalBuilder().getNewChangeSet(JournalUpdateReason::NEW_BLOCK);
        CValidationState state;
        // This signal is inside the real AbortNode, immediately before StartShutdown.
        boost::signals2::scoped_connection slot(uiInterface.ThreadSafeMessageBox.connect(
            [&](const std::string&, const std::string&, unsigned style) {
                if (style == CClientUIInterface::MSG_ERROR && IsPartialHashCrossingFatal() &&
                    state.IsError() && state.GetRejectReason() == "canonical-partial-hash-cleanup-incomplete" &&
                    changes->getChangeSet().empty()) {
                    // Install this only after observing the real AbortNode. It
                    // runs on StartShutdown's std::exit, before any Boost/global
                    // destruction while fixture-owned worker threads are alive.
                    if (std::atexit([] {
                            if (!armedProof) return;
                            auto* file = std::fopen(armedProof, "wb");
                            if (!file) std::_Exit(EXIT_FAILURE);
                            const bool wrote = std::fputs("fatal-state-discard-and-exit-confirmed\n", file) >= 0;
                            const bool closed = std::fclose(file) == 0;
                            std::_Exit(wrote && closed ? EXIT_SUCCESS : EXIT_FAILURE);
                        }) == 0) {
                        armedProof = proofFile;
                    }
                }
                return false;
            }));
        struct DisarmOnReturn { ~DisarmOnReturn() { armedProof = nullptr; } } disarm;
        activate(state, changes);
        armedProof = nullptr;
        BOOST_FAIL("StartShutdown test stub should have exited the child");
        return;
    }
    const auto proof = pathTemp / "crossing-abort-proof";
    std::string child = fs::absolute(master.argv[0]).string();
    std::string runTest = "--run_test=partial_hash_crossing_tests/production_abort_in_child_process";
    std::string delimiter = "--";
    std::string markerArg = "crossing-abort-proof";
    std::string proofPath = proof.string();
#ifdef WIN32
    // The Windows CRT joins argv into a command line before starting the child.
    const auto quotedChild = '"' + child + '"';
    const auto quotedProof = '"' + proofPath + '"';
    const char* const args[]{quotedChild.c_str(), runTest.c_str(), delimiter.c_str(),
                             markerArg.c_str(), quotedProof.c_str(), nullptr};
    BOOST_REQUIRE_EQUAL(_spawnv(_P_WAIT, child.c_str(), args), 0);
#else
    char* args[]{child.data(), runTest.data(), delimiter.data(), markerArg.data(), proofPath.data(), nullptr};
    pid_t pid;
    BOOST_REQUIRE_EQUAL(posix_spawn(&pid, child.c_str(), nullptr, nullptr, args, environ), 0);
    int status;
    pid_t waited;
    do {
        waited = waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    BOOST_REQUIRE_EQUAL(waited, pid);
    BOOST_REQUIRE(WIFEXITED(status));
    BOOST_CHECK_EQUAL(WEXITSTATUS(status), 0);
#endif
    std::ifstream input(proof.string());
    std::string marker;
    BOOST_REQUIRE(static_cast<bool>(std::getline(input, marker)));
    BOOST_CHECK_EQUAL(marker, "fatal-state-discard-and-exit-confirmed");
}

BOOST_AUTO_TEST_SUITE_END()
