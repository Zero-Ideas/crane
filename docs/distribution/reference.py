"""Offline design tests. Only temporary data, no install or network operations.
Assumes the repository already authenticated each descriptor. SHA-256 alone cannot do that.
Run with Python 3.11+.
"""
from hashlib import sha256
from pathlib import Path
import sqlite3
import tempfile
import unittest


def digest(data):
    return sha256(data).hexdigest()


SCHEMA = """
CREATE TABLE IF NOT EXISTS profile(id INTEGER PRIMARY KEY CHECK(id=1), rev INTEGER, active TEXT);
INSERT OR IGNORE INTO profile VALUES(1, 0, 'core');
CREATE TABLE IF NOT EXISTS change_request(
  request TEXT PRIMARY KEY, base INTEGER NOT NULL, previous TEXT NOT NULL,
  target TEXT NOT NULL, phase TEXT NOT NULL
    CHECK(phase IN ('staged','testing','committed','rolled_back')));
CREATE UNIQUE INDEX IF NOT EXISTS one_trial ON change_request(phase) WHERE phase='testing';
CREATE TABLE IF NOT EXISTS verified(
  scope TEXT, artifact TEXT, idx INTEGER, hash TEXT,
  PRIMARY KEY(scope,artifact,idx));
CREATE TABLE IF NOT EXISTS receipt(
  delivery TEXT PRIMARY KEY, scope TEXT NOT NULL, artifact TEXT NOT NULL);
"""


def connect(root):
    db = sqlite3.connect(root / "state.sqlite")
    db.executescript(SCHEMA)
    return db


def activate(db, key, base, target):
    # Immutable artifacts have already been staged. Only one DB row selects the live generation.
    with db:
        db.execute("BEGIN IMMEDIATE")
        existing = db.execute("SELECT base,target,phase FROM change_request WHERE request=?", (key,)).fetchone()
        if existing:
            if existing[:2] != (base, target):
                raise ValueError("KEY_REUSED")
            return existing[2]
        if db.execute("SELECT 1 FROM change_request WHERE phase='testing'").fetchone():
            raise ValueError("BUSY")
        rev, previous = db.execute("SELECT rev,active FROM profile").fetchone()
        if base != rev:
            raise ValueError("PLAN_STALE")
        db.execute("INSERT INTO change_request VALUES (?,?,?,?,'testing')", (key, base, previous, target))
        db.execute("UPDATE profile SET rev=rev+1, active=?", (target,))
    return "testing"


def finish_trial(db, key, healthy):
    with db:
        db.execute("BEGIN IMMEDIATE")
        trial = db.execute("SELECT previous FROM change_request WHERE phase='testing' AND request=?", (key,)).fetchone()
        if not trial:
            return
        if not healthy:
            db.execute("UPDATE profile SET rev=rev+1, active=?", trial)
        db.execute("UPDATE change_request SET phase=? WHERE request=?",
                   ("committed" if healthy else "rolled_back", key))


class Transfer:
    """Toy scheduler with one outstanding reservation. A real engine bound-checks and streams."""
    def __init__(self, root, db, scope, delivery, descriptor):
        self.db, self.scope, self.delivery = db, scope, delivery
        self.whole, self.chunks = descriptor
        self.stage = root / digest(scope.encode()) / self.whole
        self.stage.mkdir(parents=True, exist_ok=True)

    def missing(self):
        absent = []
        for idx, expected in enumerate(self.chunks):
            stored = self.db.execute("SELECT hash FROM verified WHERE scope=? AND artifact=? AND idx=?",
                                     (self.scope, self.whole, idx)).fetchone()
            file = self.stage / str(idx)
            if stored != (expected,) or not file.exists() or digest(file.read_bytes()) != expected:
                absent.append(idx)
        return absent

    def accept(self, idx, data, authorized):
        if not authorized:
            raise ValueError("ACCESS_REVOKED")
        if not 0 <= idx < len(self.chunks) or digest(data) != self.chunks[idx]:
            raise ValueError("CHUNK_MISMATCH")
        temp = self.stage / (str(idx) + ".tmp")
        temp.write_bytes(data)
        temp.replace(self.stage / str(idx))
        with self.db:
            self.db.execute("INSERT OR REPLACE INTO verified VALUES(?,?,?,?)",
                            (self.scope, self.whole, idx, digest(data)))

    def publish(self, authorized):
        if not authorized:
            raise ValueError("ACCESS_REVOKED")
        if self.missing():
            raise ValueError("INCOMPLETE")
        data = b"".join((self.stage / str(i)).read_bytes() for i in range(len(self.chunks)))
        if digest(data) != self.whole:
            raise ValueError("FINAL_MISMATCH")
        # Model commit and receipt idempotency, without touching a real destination.
        with self.db:
            self.db.execute("INSERT OR IGNORE INTO receipt VALUES(?,?,?)",
                            (self.delivery, self.scope, self.whole))
            row = self.db.execute("SELECT scope,artifact FROM receipt WHERE delivery=?", (self.delivery,)).fetchone()
            if row != (self.scope, self.whole):
                raise ValueError("DELIVERY_CONFLICT")
        return data


class ContractTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.db = connect(self.root)
        self.addCleanup(lambda: self.db.close())
        self.parts = [b"one", b"two", b"three"]
        self.descriptor = digest(b"".join(self.parts)), list(map(digest, self.parts))

    def restart(self):
        self.db.close()
        self.db = connect(self.root)

    def transfer(self, scope="workshop", descriptor=None):
        return Transfer(self.root,self.db,scope,"delivery-7",descriptor or self.descriptor)

    def test_recovery_and_old_ack(self):
        activate(self.db,"a",0,"core+packages")
        self.restart()
        finish_trial(self.db,"a",False)
        self.assertEqual(self.db.execute("SELECT rev,active FROM profile").fetchone(), (2,"core"))
        with self.assertRaisesRegex(ValueError,"PLAN_STALE"):
            activate(self.db,"b",0,"core+networks")
        activate(self.db,"c",2,"core+networks")
        finish_trial(self.db,"a",True)
        finish_trial(self.db,"c",True)
        self.assertEqual(self.db.execute("SELECT rev,active FROM profile").fetchone(),(3,"core+networks"))

    def test_duplicate(self):
        for _ in range(2):
            self.assertEqual(activate(self.db,"a",0,"core+packages"),"testing")
        with self.assertRaisesRegex(ValueError,"KEY_REUSED"):
            activate(self.db,"a",0,"other")
        with self.assertRaisesRegex(ValueError,"BUSY"):
            activate(self.db,"b",1,"core+studio")
        finish_trial(self.db,"a",True)
        self.assertEqual(activate(self.db,"a",0,"core+packages"),"committed")

    def test_provider_change_and_resume(self):
        job = self.transfer()
        job.accept(0,self.parts[0],True)
        with self.assertRaisesRegex(ValueError,"CHUNK_MISMATCH"):
            job.accept(1,b"bad peer",True)
        job.accept(1,self.parts[1],True)  # alternate provider
        self.restart()
        job = self.transfer()
        self.assertEqual(job.missing(),[2])
        self.assertEqual(self.transfer("elsewhere").missing(),[0,1,2])
        (job.stage / "0").write_bytes(b"damage")
        self.assertEqual(job.missing(),[0,2])
        for i in job.missing():
            job.accept(i,self.parts[i],True)
        with self.assertRaisesRegex(ValueError,"ACCESS_REVOKED"):
            job.publish(False)
        for _ in range(2):
            self.assertEqual(job.publish(True),b"onetwothree")
        self.assertEqual(self.db.execute("SELECT count(*) FROM receipt").fetchone()[0],1)

    def test_mismatch(self):
        job = self.transfer(descriptor=(digest(b"wrong"),self.descriptor[1]))
        for i,part in enumerate(self.parts):
            job.accept(i,part,True)
        with self.assertRaisesRegex(ValueError,"FINAL_MISMATCH"):
            job.publish(True)
        self.assertEqual(self.db.execute("SELECT count(*) FROM receipt").fetchone()[0],0)


if __name__ == "__main__":
    unittest.main(verbosity=2)
