"""Owner-only decision model. No service. Inputs assume prior credential and device verification."""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import tempfile
import sqlite3
from contextlib import closing


def approve(path,code,request,device,epoch=1):
    with closing(sqlite3.connect(path,timeout=30)) as db, db:
        db.execute("BEGIN IMMEDIATE")
        prior=db.execute("SELECT code, device FROM grants WHERE request=?", (request,)).fetchone()
        if prior is not None:
            return prior==(code,device)
        spent=db.execute("UPDATE invites SET remaining=remaining-1 WHERE id=? AND epoch=? AND remaining>0",
                         (code,epoch)).rowcount
        if spent!=1:
            return False
        db.execute("INSERT INTO grants VALUES(?,?,?)",(request,code,device))
        return True


with tempfile.TemporaryDirectory() as folder:
    file=Path(folder)/"issuer.sqlite"
    with closing(sqlite3.connect(file)) as db, db:
        db.executescript("""
        CREATE TABLE invites(id TEXT PRIMARY KEY,epoch INTEGER,remaining INTEGER CHECK(remaining>=0));
        CREATE TABLE grants(request TEXT PRIMARY KEY,code TEXT,device INTEGER);
        INSERT INTO invites VALUES('single',1,1),('team',1,5);
        """)
    with ThreadPoolExecutor(max_workers=8) as pool:
        for code,limit in (("single",1),("team",5)):
            assert not approve(file,code,"wrong-epoch",1,2)
            answers=list(pool.map(lambda i: approve(file,code,code+str(i),i),range(100)))
            assert sum(answers)==limit
            winner=answers.index(True)
            assert approve(file,code,code+str(winner),winner)
            assert not approve(file,code,code+str(winner),999)
    with closing(sqlite3.connect(file)) as db:
        assert db.execute("SELECT COUNT(*) FROM grants").fetchone()==(6,)
        assert db.execute("SELECT SUM(remaining) FROM invites").fetchone()==(0,)
print("Single and five-use limits held under 100 requests each, retries and request collisions.")
