#!/usr/bin/env python3
# Distributed under the Open TBC software license, see the accompanying file LICENSE.
"""Check canonical unsigned OP_PARTIAL_HASH sizes across a regtest activation."""
import hashlib
from pathlib import Path
import subprocess
import tempfile
import time

from test_framework.blocktools import create_block, create_coinbase, merkle_root_from_merkle_proof
from test_framework.mininode import CBlock, CTransaction, CTxOut, CTxIn, COutPoint, FromHex, ToHex, ser_uint256
from test_framework.script import CScript, OP_ENDIF, OP_EQUAL, OP_FALSE, OP_HASH160, OP_IF, OP_PARTIAL_HASH, OP_TRUE, hash160
from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error, disconnect_nodes_bi, sync_blocks, wait_until


TRUE = CScript([OP_TRUE])
REASON = "Non-canonical OP_PARTIAL_HASH size encoding"
# SHA-256 state after compressing 41 whole blocks of zeroes, before padding.
ZERO_2624_MIDSTATE = bytes.fromhex("32c8a7ec1a834eaf40f961366e62149299dfaf71f5baac1043db526b6cff44e0")


def digest_script(size):
    return CScript([OP_PARTIAL_HASH, hashlib.sha256(bytes(size)).digest(), OP_EQUAL])


def arguments(size, field, redeem=None):
    suffix, midstate = (bytes(33), ZERO_2624_MIDSTATE) if size == 2657 else (bytes(size), b"")
    items = [suffix, midstate, field]
    if redeem is not None:
        items.append(bytes(redeem))
    return CScript(items)


def spend(credit, script_sig=b"", script_pubkey=TRUE, fee=20000, locktime=0):
    tx, index = credit
    result = CTransaction()
    sequence = 0xfffffffe if locktime else 0xffffffff
    result.vin = [CTxIn(COutPoint(tx.sha256, index), script_sig, sequence)]
    result.vout = [CTxOut(tx.vout[index].nValue - fee, script_pubkey)]
    result.nLockTime = locktime
    result.rehash()
    return result


def block_on(node, parent, tag, txs=(), coinbase=None):
    header = node.getblockheader(parent)
    height = header["height"] + 1
    cb = coinbase if coinbase is not None else create_coinbase(height)
    cb.vin[0].scriptSig = CScript([height, tag])
    cb.rehash()
    block = create_block(int(parent, 16), cb, max(int(time.time()), header["time"] + 1))
    block.vtx.extend(txs)
    block.hashMerkleRoot = block.calc_merkle_root()
    block.solve()
    return block


def accept_block(node, block):
    assert_equal(node.submitblock(ToHex(block)), None)
    assert_equal(node.getbestblockhash(), block.hash)


def send(node, tx):
    assert_equal(node.sendrawtransaction(ToHex(tx), True), tx.hash)


def reject(node, tx):
    assert tx.hash not in node.getrawmempool()
    assert tx.hash not in node.getrawnonfinalmempool()
    assert_raises_rpc_error(-26, REASON, node.sendrawtransaction, ToHex(tx), True)
    assert tx.hash not in node.getrawmempool()
    assert tx.hash not in node.getrawnonfinalmempool()


def gbt_ids(template):
    return [row["txid"] for row in template["transactions"]]


def gbt_block(node, template):
    parent = template["previousblockhash"]
    assert_equal(node.getbestblockhash(), parent)
    txs = [FromHex(CTransaction(), row["data"]) for row in template["transactions"]]
    for row, tx in zip(template["transactions"], txs):
        tx.rehash()
        assert_equal(tx.hash, row["txid"])
    block = block_on(node, parent, b"gbt", txs)
    block.nVersion = template["version"]
    block.nBits = int(template["bits"], 16)
    block.nTime = template["curtime"]
    block.solve()
    assert_equal(node.getblocktemplate({"mode": "proposal", "data": ToHex(block)}), None)
    return block


def check_candidate(node, candidate, ordered_ids):
    """Bind this process's candidate to the whole expected transaction sequence."""
    assert_equal(candidate["prevhash"], node.getbestblockhash())
    assert_equal(candidate["height"], node.getblockcount() + 1)
    assert_equal(candidate["num_tx"], 1 + len(ordered_ids))
    # Version 10 coinbase IDs use TBC's transaction hash, not SHA256d(raw).
    coinbase = int(node.decoderawtransaction(candidate["coinbase"])["txid"], 16)
    root = merkle_root_from_merkle_proof(coinbase, candidate["merkleProof"])
    block = CBlock()
    leaves = [ser_uint256(coinbase)] + [ser_uint256(int(txid, 16)) for txid in ordered_ids]
    assert_equal(root, block.get_merkle_root(leaves))
    block.hashPrevBlock = int(candidate["prevhash"], 16)
    block.nBits = int(candidate["nBits"], 16)
    block.nTime = candidate["time"]
    block.nVersion = candidate["version"]
    block.hashMerkleRoot = root
    return block


def check_candidate_validity(node, candidate, ordered_txs):
    block = check_candidate(node, candidate, [tx.hash for tx in ordered_txs])
    block.vtx = [FromHex(CTransaction(), candidate["coinbase"])] + list(ordered_txs)
    assert_equal(node.getblocktemplate({"mode": "proposal", "data": ToHex(block)}), None)
    return block


def mine_candidate(node, candidate, ordered_ids):
    block = check_candidate(node, candidate, ordered_ids)
    block.solve()
    assert_equal(node.submitminingsolution({"id": candidate["id"], "nonce": block.nNonce, "time": block.nTime}), True)
    assert_equal(node.getbestblockhash(), block.hash)
    assert_equal(node.getblock(block.hash)["tx"][1:], ordered_ids)
    return block.hash


class PartialHashCanonicalSizeTest(BitcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 5
        self.setup_clean_chain = True
        common = ["-genesisactivationheight=20", "-partialhashcanonicalsizeheight=110",
                  "-promiscuousmempoolflags=0", "-acceptnonstdoutputs=1", "-standalone",
                  "-par=2", "-jbafillafternewblock=1", "-blockmintxfee=0.010000",
                  "-mempoolminfeerate=1", "-maxgenesisgracefulperiod=0", "-checknonfinalfreq=100",
                  "-persistmempool=1", "-whitelist=127.0.0.1"]
        self.extra_args = [common + ["-blockcandidatevaliditytest={}".format(precheck)]
                           for precheck in (0, 0, 1, 0, 1)]

    def check_init(self):
        for network, value, message in (
                ("-testnet", "110", "-partialhashcanonicalsizeheight is only allowed on regtest"),
                ("-regtest", "110abc", "Invalid -partialhashcanonicalsizeheight value '110abc'"),
                ("-regtest", "-1", "Canonical OP_PARTIAL_HASH activation height must be between"),
                ("-regtest", "2147483647", "Canonical OP_PARTIAL_HASH activation height must be between")):
            with tempfile.TemporaryDirectory(prefix="partial-hash-init-") as datadir:
                cmd = self.nodes[0].binary + ["-datadir=" + datadir, network, "-listen=0", "-server=0",
                                              "-excessiveblocksize=0", "-maxstackmemoryusageconsensus=0",
                                              "-partialhashcanonicalsizeheight=" + value]
                p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                   universal_newlines=True, timeout=30)
                assert p.returncode != 0 and message in p.stdout, (p.returncode, p.stdout)

    def prepare(self):
        node = self.nodes[0]
        self.redeem = digest_script(64)
        first = block_on(node, node.getbestblockhash(), b"credit")
        accept_block(node, first)
        # submitblock rejects a P2SH coinbase output even before Genesis.
        pre = spend((first.vtx[0], 0), script_pubkey=CScript([OP_HASH160, hash160(self.redeem), OP_EQUAL]))
        accept_block(node, block_on(node, first.hash, b"pre-genesis", [pre]))
        self.pre_bad = spend((pre, 0), arguments(64, b"\x40\x00", self.redeem))
        node.generate(18)
        assert_equal(node.getblockcount(), 20)

        inactive = CScript([OP_FALSE, OP_IF, bytes(64), b"", b"\x40\x00", OP_PARTIAL_HASH, OP_ENDIF, OP_TRUE])
        outputs = [("bad", self.redeem), ("low", TRUE), ("good", TRUE), ("fresh", self.redeem),
                   ("128", digest_script(128)), ("256", digest_script(256)), ("2657", digest_script(2657)),
                   ("inactive", inactive), ("extra", TRUE), ("pending", self.redeem), ("pending_bad", self.redeem)]
        cb = create_coinbase(21)
        cb.vout = [CTxOut(2000000, script) for _, script in outputs]
        accept_block(node, block_on(node, node.getbestblockhash(), b"post-genesis", coinbase=cb))
        get = {name: (cb, i) for i, (name, _) in enumerate(outputs)}
        self.bad = spend(get["bad"], arguments(64, b"\x40\x00"))
        self.child = spend((self.bad, 0))
        self.low = spend(get["low"], script_pubkey=self.redeem, fee=5)
        self.cpfp = spend((self.low, 0), arguments(64, b"\x40\x00"))
        self.good = spend(get["good"])
        self.fresh = spend(get["fresh"], arguments(64, b"\x40\x00"))
        self.positive = [spend(get[str(size)], arguments(size, field))
                         for size, field in [(128, b"\x80"), (256, b"\x00\x01"), (2657, b"\x61\x0a")]]
        self.positive.append(spend(get["inactive"]))
        self.extra = spend(get["extra"])
        self.pending = spend(get["pending"], arguments(64, b"\x40"), locktime=111)
        self.pending_bad = spend(get["pending_bad"], arguments(64, b"\x40\x00"), locktime=110)
        self.seed = [self.bad, self.child, self.low, self.cpfp, self.good]

        self.common_tip = node.generate(87)[-1]
        sync_blocks(self.nodes)
        for peer in self.nodes:
            assert_equal(peer.getblockcount(), 108)
            assert_equal(peer.getbestblockhash(), self.common_tip)
        self.now = int(time.time()) + 300
        for peer in self.nodes:
            peer.setmocktime(self.now)
        for tx in self.seed:
            send(node, tx)
        ids = {tx.hash for tx in self.seed}
        for peer in self.nodes:
            wait_until(lambda: set(peer.getrawmempool()) == ids, timeout=60)
            assert_equal(peer.getmempoolinfo()["journalsize"], 5)
        for i in range(len(self.nodes) - 1):
            disconnect_nodes_bi(self.nodes, i, i + 1)
        for peer in self.nodes:
            wait_until(lambda: not peer.getpeerinfo(), timeout=10)

    def rollback_reconnect(self, node):
        node.invalidateblock(self.bridge.hash)
        assert_equal(node.getbestblockhash(), self.common_tip)
        node.reconsiderblock(self.bridge.hash)
        assert_equal(node.getbestblockhash(), self.bridge.hash)

    def check_gbt_cache(self, node):
        initial = node.getblocktemplate()
        assert_equal(gbt_ids(initial), [self.good.hash])
        self.rollback_reconnect(node)
        send(node, self.extra)
        node.setmocktime(self.now + 5)
        cached = node.getblocktemplate()
        assert_equal(gbt_ids(cached), [self.good.hash])
        gbt_block(node, cached)
        node.setmocktime(self.now + 6)
        refreshed = node.getblocktemplate()
        assert_equal(set(gbt_ids(refreshed)), {self.good.hash, self.extra.hash})
        block = gbt_block(node, refreshed)
        accept_block(node, block)
        assert_equal(node.getblock(block.hash)["tx"][1:], gbt_ids(refreshed))
        return block

    def check_fbb_cache(self, node, timer_only):
        candidate = node.getminingcandidate(True)
        check_candidate_validity(node, candidate, [self.good])
        self.rollback_reconnect(node)
        send(node, self.extra)
        if timer_only:
            # First GBT template on this node. CreateNewBlock incorporates extra
            # and clears the shared assembler latch without updating FBB's cache.
            assert_equal(set(gbt_ids(node.getblocktemplate())), {self.good.hash, self.extra.hash})
            node.setmocktime(self.now + 5)
            check_candidate_validity(node, node.getminingcandidate(True), [self.good])
            node.setmocktime(self.now + 6)
        # With time frozen at nStart, only the assembler latch can refresh FBB.
        # In the timer-only case the preceding +5 assertion established it was clear.
        def refreshed():
            nonlocal candidate
            candidate = node.getminingcandidate(True)
            return candidate["num_tx"] == 3

        wait_until(refreshed, timeout=15)
        check_candidate_validity(node, candidate, [self.good, self.extra])
        mine_candidate(node, candidate, [self.good.hash, self.extra.hash])

    def save_pre_activation_pool(self, node):
        # Save a real pre-activation dump. Restoring an already-clean dump would
        # not exercise validation of historical entries by LoadMempool.
        send(node, self.pending_bad)
        assert self.pending_bad.hash in node.getrawnonfinalmempool()
        self.stop_node(node.index)
        pool_file = Path(node.datadir) / "regtest" / "mempool.dat"
        self.old_pool = pool_file.read_bytes()
        self.start_node(node.index, self.extra_args[node.index] + ["-connect=0"])
        node.setmocktime(self.now)
        wait_until(lambda: set(node.getrawmempool()) == {tx.hash for tx in self.seed}, timeout=30)
        wait_until(lambda: self.pending_bad.hash in node.getrawnonfinalmempool(), timeout=30)

    def check_consensus_and_reload(self, node):
        for label, tx in ((b"post", self.fresh), (b"p2sh", self.pre_bad)):
            reject(node, tx)
            invalid = block_on(node, self.bridge.hash, label, [tx])
            assert_equal(node.submitblock(ToHex(invalid)), "blk-bad-inputs")
            assert_equal(node.getbestblockhash(), self.bridge.hash)

        for tx in self.positive:
            send(node, tx)
        template = node.getblocktemplate()
        assert_equal(set(gbt_ids(template)), {tx.hash for tx in [self.good] + self.positive})
        block = gbt_block(node, template)
        accept_block(node, block)
        assert_equal(node.getblock(block.hash)["tx"][1:], gbt_ids(template))
        wait_until(lambda: self.pending_bad.hash not in node.getrawnonfinalmempool(), timeout=30)
        assert self.pending_bad.hash not in node.getrawmempool()
        send(node, self.pending)
        assert self.pending.hash in node.getrawnonfinalmempool()
        self.stop_node(node.index)
        pool_file = Path(node.datadir) / "regtest" / "mempool.dat"
        pool_file.write_bytes(self.old_pool)
        self.start_node(node.index, self.extra_args[node.index] + ["-connect=0"])
        wait_until(lambda: self.low.hash in node.getrawmempool(), timeout=30)
        wait_until(lambda: self.pending.hash in node.getrawnonfinalmempool(), timeout=30)
        assert_equal(set(node.getrawmempool()), {self.low.hash})
        accept_block(node, block_on(node, block.hash, b"finalize-nlocktime"))
        wait_until(lambda: self.pending.hash in node.getrawmempool(), timeout=30)
        assert self.pending.hash not in node.getrawnonfinalmempool()

    def check_reorg(self, node, old109):
        old110 = block_on(node, old109, b"110A")
        accept_block(node, old110)
        legal_child = spend((self.good, 0))
        send(node, legal_child)
        # Exercise the two RPC views before/after the switch without mining either.
        def snapshot():
            tmpl = node.getblocktemplate()
            ids = gbt_ids(tmpl)
            assert legal_child.hash in ids
            assert self.bad.hash not in ids
            check_candidate(node, node.getminingcandidate(True), ids)
            return ids

        snapshot()
        path = Path(node.datadir) / "regtest" / "bitcoind.log"
        with path.open("rb") as log:
            log.seek(0, 2)
            parent = self.common_tip
            for tag in (b"109B", b"110B", b"111B"):
                fork = block_on(node, parent, tag)
                parent = fork.hash
                assert node.submitblock(ToHex(fork)) in (None, "inconclusive")
                assert_equal(node.getblockheader(fork.hash)["hash"], fork.hash)
            assert_equal(node.getbestblockhash(), fork.hash)
            ids = set(node.getrawmempool())
            assert {self.good.hash, legal_child.hash} <= ids
            assert self.bad.hash not in ids
            assert self.child.hash not in ids and self.cpfp.hash not in ids
            assert self.good.hash in snapshot()
            for line in log.read().decode("utf8", errors="replace").splitlines():
                assert not (legal_child.hash in line and REASON in line), line

    def run_test(self):
        self.check_init()
        self.prepare()
        baseline, gbt_off, gbt_on, fbb_off, fbb_on = self.nodes
        self.bridge = block_on(baseline, self.common_tip, b"empty109")
        before = gbt_ids(baseline.getblocktemplate())
        assert_equal(set(before), {tx.hash for tx in self.seed})
        old109 = mine_candidate(baseline, baseline.getminingcandidate(True), before)
        self.save_pre_activation_pool(gbt_on)
        for node in self.nodes[1:]:
            accept_block(node, self.bridge)
            assert_equal(set(node.getrawmempool()), {self.good.hash, self.low.hash})
            info = node.getmempoolinfo()
            assert_equal((info["size"], info["journalsize"]), (2, 1))

        mined110 = self.check_gbt_cache(gbt_off)
        self.check_consensus_and_reload(gbt_on)
        self.check_fbb_cache(fbb_off, timer_only=False)
        self.check_fbb_cache(fbb_on, timer_only=True)
        self.check_reorg(baseline, old109)

        gbt_off.invalidateblock(mined110.hash)
        assert_equal(gbt_off.getbestblockhash(), self.bridge.hash)
        reject(gbt_off, self.fresh)
        gbt_off.invalidateblock(self.bridge.hash)
        assert_equal(gbt_off.getbestblockhash(), self.common_tip)
        send(gbt_off, self.fresh)
        # Use default script admission flags for the 109 compatibility control.
        args = [arg for arg in self.extra_args[1] if not arg.startswith("-promiscuousmempoolflags=")]
        self.restart_node(1, args + ["-connect=0"])
        assert_equal(gbt_off.getbestblockhash(), self.common_tip)
        reject(gbt_off, self.fresh)
        assert_equal(gbt_off.submitblock(baseline.getblock(old109, 0)), None)
        assert_equal(gbt_off.getbestblockhash(), old109)
        assert self.bad.hash in gbt_off.getblock(old109)["tx"]


if __name__ == "__main__":
    PartialHashCanonicalSizeTest().main()
