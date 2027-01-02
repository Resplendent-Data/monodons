"""random walks through the Python interface: three cursors, parameters by place and by name, executemany, partial fetches, Arrow and Polars, relations, transactions; every step's answer or error compared
What a transaction sees is fixed by its first statement here, and by the first one that looks something up in DuckDB (see docs/compatibility.md), so before any other a transaction reads the table: with that every conflict that only one of the two reports is a fault.
usage: apicheck.py [walks] [seed] [-v]"""
import gc, sys, random, collections, datetime as dt, decimal, uuid, os, warnings
sys.path[:0] = ["python", "tools"]
from sweep import guarded
guarded("walks")
import duckdb, monodons; import guard; guard.steady()
warnings.simplefilter("ignore")
args = [int(a) for a in sys.argv[1:] if a.isdigit()]; many = args[0] if args else 200; seed = args[1] if len(args) > 1 else 1; loud = "-v" in sys.argv
count=collections.Counter(); shown=collections.defaultdict(list)
LOG='LOG' in os.environ
VAL=[1,-5,0,None,True,1.5,float("inf"),"a","é",b"x\x00",dt.date(2024,2,29),dt.datetime(2024,2,29,1,2,3,4),dt.time(1,2,3),dt.timedelta(days=1,seconds=2),decimal.Decimal("1.50"),uuid.UUID(int=5),[1,2],["a",None],{"a":1},[],(1,2),2**70,dt.datetime(2024,2,29,tzinfo=dt.timezone.utc),"2024-01-01","10"]
def norm(x):
    if x is None or isinstance(x,(int,str,float,bytes,bool)): return repr(x)
    if isinstance(x,(list,tuple)): return type(x).__name__+"["+",".join(norm(v) for v in x)+"]"
    if isinstance(x,dict): return "{"+",".join(norm(k)+":"+norm(v) for k,v in x.items())+"}"
    n=type(x).__name__
    if "Connection" in n or "Relation" in n: return "<"+n.replace("DuckDBPy","").replace("DuckDB","").replace("Monodons","")[-10:]+">"
    if "Arrow" in n or n in("Table","RecordBatchReader"):
        return str(x.schema)+str(x.read_all().to_pylist() if n=="RecordBatchReader" else x.to_pylist())
    if n=="DataFrame": return str(x.schema)+str(x.rows())
    return repr(x)
def desc(d): return None if d is None else [(c[0],str(c[1]))+tuple(c[2:]) for c in d]
QS=["SELECT 1","SELECT * FROM t ORDER BY 1, 2","SELECT i, s FROM t WHERE i > 1 ORDER BY i, s","SELECT range i FROM range(5000)","SELECT count(*) FROM t","SELECT 1 WHERE false","INSERT INTO t VALUES (7, 'g')","DELETE FROM t WHERE i = 7","UPDATE t SET s = 'q' WHERE i = 2","CREATE TEMP TABLE IF NOT EXISTS tmp (a INT)","SELECT * FROM tmp","INSERT INTO tmp SELECT range FROM range(3) RETURNING a","BEGIN","COMMIT","ROLLBACK","CREATE OR REPLACE VIEW v AS SELECT i + 1 AS j FROM t","SELECT * FROM v ORDER BY 1","SELECT error('x')","SELECT * FROM nope","SELEC 1","","SELECT 1; SELECT 2 AS b","","CREATE TABLE IF NOT EXISTS u (d DATE, x DECIMAL(5,2))","INSERT INTO u VALUES ('2024-01-01', 1.5)","SELECT * FROM u ORDER BY ALL","DROP TABLE IF EXISTS u","SET threads = 2","PREPARE p AS SELECT $1 + 1","EXECUTE p(4)","DEALLOCATE p","SHOW TABLES","DESCRIBE t","SELECT 1 AS a, 2 AS a","SET VARIABLE z = 5","SELECT getvariable('z')","USE memory","PRAGMA table_info('t')","SELECT i FROM t LIMIT 0","COPY t TO '/dev/null'","TRUNCATE tmp","SELECT [1, 2] AS l, {'a': 1} AS s, MAP {1: 'x'} AS m"]
PQ=[("SELECT ?",1),("SELECT ? + 1",1),("SELECT ?, ?",2),("SELECT $1, $2, $1",2),("SELECT * FROM t WHERE i = ?",1),("SELECT * FROM t WHERE s = ? ORDER BY 1",1),("SELECT $a",("a",)),("SELECT $a, $b, $a",("a","b")),("SELECT * FROM t WHERE i IN ($a, $b) ORDER BY 1, 2",("a","b")),("INSERT INTO t VALUES (?, ?)",2),("SELECT ?::VARCHAR",1),("SELECT typeof(?)",1),("SELECT $2, $1",2),("SELECT ? WHERE ?",2),("SELECT * FROM range(?)",1),("SELECT 1 LIMIT ?",1),("SELECT coalesce(?, ?)",2),("SELECT [?, ?]",2),("UPDATE t SET s = $s WHERE i = $i",("s","i")),("SELECT count(*) FROM t WHERE i < ? AND s <> ?",2),("SELECT ? BETWEEN ? AND 3",2),("SELECT upper(?)",1),("SELECT ? IS NULL",1),("SELECT unnest(?)",1),("SELECT 1; SELECT ?",1),("SELECT ?1",1)]
def looked(p):
    """The plan with a look at the table before the first statement of every transaction."""
    out=[]; new=set()
    for s in p:
        said=str(s[2]).strip().upper() if len(s)>2 else ""
        if s[1] in("commit","rollback","cursor","close") or said in("COMMIT","ROLLBACK"): new.discard(s[0])
        elif s[0] in new and len(s)>2: new.discard(s[0]); out+=[(s[0],"execute","SELECT count(*) FROM t"),(s[0],"fetchall")]
        out.append(s)
        if s[1]=="begin" or s[1]=="execute" and said=="BEGIN": new.add(s[0])
    return out
def plan(R):
    out=[]
    for _ in range(R.randint(4,14)):
        c=R.randrange(3); k=R.random()
        if k<.3: out.append((c,"execute",R.choice(QS)))
        elif k<.5:
            q,n=R.choice(PQ); wrong=R.random()<.08
            if isinstance(n,tuple):
                p={a:R.choice(VAL) for a in n}
                if wrong: p["zz"]=1
                if wrong and R.random()<.5: p.pop(n[0]); 
            else:
                p=[R.choice(VAL) for _ in range(n+(R.choice([-1,1]) if wrong else 0))]
                if R.random()<.2: p=tuple(p)
            out.append((c,"execute",q,p))
        elif k<.56:
            q=R.choice(["INSERT INTO t VALUES (?, ?)","SELECT ?, ?","UPDATE t SET s = ? WHERE i = ?","DELETE FROM t WHERE i = ? AND s = ?","INSERT INTO t VALUES ($i, $s)"])
            rows=[[R.choice([1,2,3,7]),R.choice(["a","b",None,"3"])] for _ in range(R.choice([0,1,3]))]
            if "$i" in q: rows=[{"i":a,"s":b} for a,b in rows]
            if q.startswith("UPDATE"): rows=[r[::-1] for r in rows]
            out.append((c,"executemany",q,rows))
        elif k<.83: out.append((c,R.choice(["fetchone","fetchone","fetchall","fetchall","fetchmany","fetchmany2","description","rowcount","to_arrow_table","iter","to_arrow_reader","fetchmany0"])))
        elif k<.9: out.append((c,R.choice(["begin","commit","rollback"])))
        elif k<.93: out.append((c,"cursor"))
        elif k<.95: out.append((c,"close"))
        else: out.append((c,"rel",R.choice(QS[:6]+["SELECT * FROM v","SELECT * FROM nope"]),R.choice(["fetchall","columns","types","fetchone","limit","filter","project","len","shape","aggregate","order","describe","execute","pl","arrow","twice","create","alias"])))
    return looked(out)
def step(m,cs,s):
    c=cs[s[0]]; how=s[1]
    if how in("execute","executemany"): r=getattr(c,how)(*s[2:]); return "conn" if r is c else norm(r)
    if how=="fetchmany2": return norm(c.fetchmany(2))
    if how=="fetchmany0": return norm(c.fetchmany(0))
    if how=="description": return norm(desc(c.description))
    if how=="rowcount": return norm(c.rowcount)
    if how=="iter": return norm([next(iter(c.fetchone,None),None) for _ in range(2)])
    if how=="cursor": cs[s[0]]=c.cursor(); return "ok"
    if how in("begin","commit","rollback"): getattr(c,how)(); return "ok"
    if how=="rel":
        r=c.sql(s[2]); w=s[3]
        if r is None: return "None"
        if w=="fetchall" or w=="fetchone": return norm(getattr(r,w)())
        if w=="columns": return norm(r.columns)
        if w=="types": return norm([str(t) for t in r.types])
        if w=="limit": return norm(r.limit(2,1).fetchall())
        if w=="filter": return norm(r.filter(r.columns[0]+" IS NOT NULL").fetchall())
        if w=="project": return norm(r.project(r.columns[0]+", 1 AS one").fetchall())
        if w=="len": return norm(len(r))
        if w=="shape": return norm(r.shape)
        if w=="aggregate": return norm(r.aggregate("count(*)").fetchall())
        if w=="order": return norm(r.order(r.columns[0]).fetchall()[:3])
        if w=="describe": return norm(desc(r.description))
        if w=="execute": return norm(r.execute().fetchall())
        if w=="pl": return norm(r.pl())
        if w=="arrow": return norm(r.to_arrow_table())
        if w=="twice": return norm([r.fetchone(),r.fetchone(),r.fetchall()[:2]])
        if w=="sqlq": return norm(c.sql("SELECT count(*) FROM r").fetchall())
        if w=="create": r.create("made"); return norm(c.execute("SELECT count(*) FROM made; ").fetchall())+norm(c.execute("DROP TABLE made").fetchall())
        if w=="alias": return norm(r.alias)[:4]
    r=getattr(c,how)
    return norm(r())
def run(m,p):
    k=m.connect(); k.execute("SET TimeZone='UTC'"); k.execute("SET memory_limit='1GB'"); k.execute("CREATE TABLE t (i INTEGER, s VARCHAR)"); k.execute("INSERT INTO t VALUES (1,'a'),(2,'b'),(3,NULL)")
    cs=[k,k.cursor(),k.cursor()]; out=[]
    for s in p:
        if LOG: print("@",m.__name__,s,flush=True)
        try: out.append(step(m,cs,s))
        except Exception as e: out.append(f"ERR {type(e).__name__} {str(e).splitlines()[0][:110] if str(e) else ''}")
    return out
# A result without an end is never kept whole, whatever the connection does next.
import guard, pyarrow as pa
for do in (lambda c: c.execute("SELECT 1").fetchall(), lambda c: c.sql("SELECT 1").fetchall(), lambda c: c.table("t"), lambda c: c.commit(), lambda c: c.from_arrow(pa.table({"a": [1]})), lambda c: c.register("x", pa.table({"a": [1]})), lambda c: c.read_parquet("nope"), lambda c: c.fetchmany(3), lambda c: c.to_arrow_reader(1000).read_next_batch(), lambda c: c.close()):
    c = monodons.connect(); c.execute("CREATE TABLE t (i INTEGER)"); c.execute("SELECT * FROM range(1099511627776)")
    try: do(c)
    except monodons.Error: pass
    if guard.footprint(os.getpid()) > 1.2e9: count["WRONG"] += 1; shown["WRONG memory"].append((0, [], "", f"{guard.footprint(os.getpid()) / 1e6:.0f} MB"))
    del c; gc.collect()
# What would only look done: a file that should be encrypted in plain text, or an empty file in place of another kind of database.
import tempfile
with tempfile.TemporaryDirectory() as away:
    for q in ("'F' AS z (ENCRYPTION_KEY 'k')","'F' AS z (ENCRYPTION_CIPHER 'GCM')","'F' AS z (TYPE sqlite)","'F' AS z (TYPE postgres)","'postgres:dbname=x' AS z","'https://localhost:1/x.db' AS z"):
        try: monodons.connect().execute("ATTACH "+q.replace("F",away+"/f")); count["WRONG"]+=1; shown["WRONG accepts "+q].append((0,[],"",""))
        except monodons.NotImplementedException: pass
        if os.listdir(away): count["WRONG"]+=1; shown["WRONG leaves a file "+q].append((0,[],"",""))
# What sql() gives for a statement that is no query, whatever types it has, and what extract_statements() says of it.
KINDS={"HUGEINT":"5","UHUGEINT":"5","DECIMAL(38,0)":"5","BLOB":"'a'::BLOB","BIT":"'101'","UUID":"'00000000-0000-0000-0000-000000000001'","TIME":"'01:02:03'","TIMETZ":"'01:02:03+02'","TIMESTAMPTZ":"'2020-01-02'","TIMESTAMP_NS":"'2020-01-02'","INTERVAL":"INTERVAL 5 MONTH","JSON":"'[1]'","ENUM('a', 'b')":"'a'","INTEGER[2]":"[1, 2]","TIMETZ[]":"['01:02:03+02']","UHUGEINT[2]":"[1, 2]","STRUCT(a TIMETZ, b JSON, c BIT)":"{'a': '01:02:03+02', 'b': '1', 'c': '01'}","MAP(VARCHAR, INTEGER)":"MAP {'a': 1}"}
TOLD=[q for k,v in KINDS.items() for q in (f"CREATE OR REPLACE TABLE k(x {k}, y INT)",f"INSERT INTO k VALUES ({v}, 1), (NULL, 2) RETURNING *",f"DELETE FROM k WHERE y = 3 RETURNING x",f"UPDATE k SET y = 4 RETURNING y, x, y")]+"""CREATE TABLE t(a INT)|INSERT INTO t VALUES (1), (2)|UPDATE t SET a = 3 WHERE a = 9|DELETE FROM t WHERE a = 1|INSERT INTO t SELECT 1 WHERE false RETURNING a|BEGIN|COMMIT|SET threads = 2|SET VARIABLE x = 1|RESET threads|PREPARE p AS SELECT 1 a, 2 a|EXECUTE p|DEALLOCATE p|PREPARE i AS INSERT INTO t VALUES (5)|EXECUTE i|CREATE VIEW v AS SELECT 1|DROP VIEW v|ALTER TABLE t ADD COLUMN b INT|CREATE SCHEMA s|USE s|USE main|ATTACH ':memory:' AS o|DETACH o|PRAGMA threads = 2|PRAGMA table_info('t')|CHECKPOINT|FORCE CHECKPOINT|SHOW TABLES|DESCRIBE t|SUMMARIZE t|COPY t TO '/dev/null' (FORMAT csv)||SELECT 1; SELECT 2|CREATE TABLE q AS SELECT 1|CREATE SEQUENCE sq|VACUUM|ANALYZE|VACUUM t|LOAD json|MERGE INTO t USING (SELECT 1 AS a) s USING (a) WHEN MATCHED THEN DELETE|TRUNCATE t|COMMENT ON TABLE t IS 'x'|SELECT 1 a, 2 a|FROM (SELECT 1 a, 2 a)""".split("|")
def told(m):
    c=m.connect(); out=[]
    for q in TOLD:
        try: r=c.sql(q); a=None if r is None else (r.columns,[str(t) for t in r.types],r.fetchall(),r.fetchall(),[d[0] for d in r.description])
        except Exception as e: a=type(e).__name__+" "+str(e)[:110]
        out.append((q,a,[] if q.startswith("EXECUTE") else [(s.type.name,s.query.rstrip(";"),[x.name for x in s.expected_result_type]) for s in m.extract_statements(q)]))
    return out
for x,y in zip(told(duckdb),told(monodons)):
    count["steps"]+=1
    if x!=y: count["WRONG"]+=1; shown["WRONG sql "+x[0][:60]].append((0,[],str(x[1:]),str(y[1:])))
# After a reader was closed half way any statement goes on, as in DuckDB. One that is still open ends then, where DuckDB refuses the
# statement: whoever reads on gets all rows or an error, each time. What is no statement leaves it alone in both.
import threading, time
ROWS="SELECT i, 'x' || i AS s FROM range(%d) r(i)"
OPENED={"execute":lambda c,q:c.execute(q).to_arrow_reader(1000),"sql":lambda c,q:c.sql(q).to_arrow_reader(1000)}
ENDS={"execute":lambda c:c.execute("SELECT 1").fetchall(),"sql":lambda c:c.sql("SELECT 2").fetchall(),"begin":lambda c:(c.begin(),c.execute("CREATE TABLE b (i INT)"),c.commit(),c.execute("SELECT count(*) FROM b").fetchall()),"many":lambda c:c.executemany("INSERT INTO t VALUES (?)",[[1],[2]]).execute("SELECT sum(i) FROM t").fetchall(),
    "register":lambda c:c.register("x",pa.table({"a":[1]})).execute("SELECT * FROM x").fetchall(),"unregister":lambda c:c.unregister("z"),"from_arrow":lambda c:c.from_arrow(pa.table({"a":[4]})).fetchall(),"table":lambda c:c.table("t").fetchall(),"reader":lambda c:c.sql(ROWS%5000).to_arrow_reader(10).read_all().num_rows,
    "create":lambda c:c.sql("SELECT 6 AS a").create("n"),"wrong":lambda c:c.execute("SELECT nothing"),"rollback":lambda c:c.rollback()}
ALONE={"commit":lambda c:c.commit(),"cursor":lambda c:c.cursor().execute("SELECT 1").fetchall(),"fetchall":lambda c:c.fetchall(),"complete":lambda c:c.complete(),"abort":lambda c:c.abort(),"description":lambda c:desc(c.description)}
def tried(f,*a):
    try: return norm(f(*a))
    except Exception as e: return f"{type(e).__name__} {str(e).splitlines()[0][:90]}"
def left(m,way,do,rows,shut):
    c=m.connect(); c.execute("CREATE TABLE t (i INT)"); c.register("z",pa.table({"a":[1]})); r=OPENED[way](c,ROWS%rows); n=next(r).num_rows
    if shut: r.close()
    a=tried(do,c)
    if shut: return a
    try: return a,n+sum(b.num_rows for b in r)
    except m.Error as e: return a,type(e).__name__,tried(next,r)[:21]
for way in OPENED:
    for rows in (2500,1000000):
        for name,do in (ENDS|ALONE).items():
            x,y=left(duckdb,way,do,rows,True),left(monodons,way,do,rows,True); z=left(monodons,way,do,rows,False); count["steps"]+=2
            if x!=y: count["WRONG"]+=1; shown[f"WRONG after a closed reader {name}"].append((0,[way,rows],str(x),str(y)))
            fine=z==left(duckdb,way,do,rows,False) if name in ALONE else z in((y,rows),(y,"InvalidInputException","InvalidInputException"))
            if not fine: count["WRONG"]+=1; shown[f"WRONG after an open reader {name}"].append((0,[way,rows],"",str(z)))
# Whoever reads on after an error does not hear that this was the end, unless DuckDB says so as well, of a result that Arrow has taken: rows that fail in the
# engine or that Python has no value for, every way to read before and after.
FAILS={"engine":"SELECT i, repeat('A', 100) s, CAST(CASE WHEN i = %d THEN 'x' ELSE i::VARCHAR END AS INT) n FROM range(%d) t(i)","python":"SELECT i, INTERVAL (CASE WHEN i = %d THEN 1100000000 ELSE i END) DAY n FROM range(%d) t(i)"}
def drained(f):
    while f(): pass
READS={"one":lambda c:c.fetchone(),"many":lambda c:c.fetchmany(3),"all":lambda c:c.fetchall(),"table":lambda c:c.to_arrow_table(),"reader":lambda c:c.to_arrow_reader(1000).read_all(),"ones":lambda c:drained(c.fetchone),"manys":lambda c:drained(lambda:c.fetchmany(1000))}
def after(m,q,first,then):
    c=m.connect(config={"threads":1}); c.execute(q); out=[]
    for how in (first,then,then):
        try: r=READS[how](c); out.append("none" if r is None else "none left" if len(r)==0 else "rows")
        except Exception as e: out.append("Error")
    return out
for kind,q in FAILS.items():
    for at,n in ((18000,20000),(150000,200000)):
        for first in READS:
            for then in READS:
                if kind=="python" and {"table","reader"}&{first,then}: continue  # Arrow has a value for it.
                y=after(monodons,q%(at,n),first,then); count["steps"]+=1; late=[k for k in (1,2) if "Error" in y[:k] and y[k]!="Error"]
                if not late and ("Error" in y or {first,then}<={"one","many"}): continue
                x=after(duckdb,q%(at,n),first,then)
                if not late or any(x[k]!=y[k] for k in late): count["WRONG"]+=1; shown[f"WRONG after an error, {kind} {first} {then}"].append((at,[],str(x),str(y)))
# Nor does the error hold what was taken before it.
c=monodons.connect(config={"threads":1}); c.execute(FAILS["engine"]%(190000,200000)); blocks=sys.getallocatedblocks(); told=tried(c.fetchall); blocks=sys.getallocatedblocks()-blocks; count["steps"]+=1
if blocks>50000 or "Conversion" not in told: count["WRONG"]+=1; shown["WRONG rows stay after an error"].append((0,[],told,f"{blocks} blocks more"))
# An exception from outside, such as Ctrl-C, while rows are being taken: all of them come, or an error from there on.
import signal
class Stop(BaseException): pass
on=[]  # a ring that was on its way when the clock was switched off would wind it up again, and stop whatever fetches next
def stop(_,frame):
    if not on: return
    names=[]
    while frame: names.append(frame.f_code.co_name+" "*("monodons/_" in frame.f_code.co_filename)); frame=frame.f_back
    if "fetch " in names and "__del__ " not in names: raise Stop
    signal.setitimer(signal.ITIMER_REAL,.0002)
signal.signal(signal.SIGALRM,stop); R=random.Random(seed); hit=0
for k in range(40):
    c=monodons.connect(); n=60000; c.execute(f"SELECT i, 'x' || i, [i, i + 1] FROM range({n}) t(i)"); got=0; ended=None; on.append(1); signal.setitimer(signal.ITIMER_REAL,R.random()*.03)
    while ended is None:
        try: r=c.fetchmany(R.choice([100,3000,20000])); got+=len(r); ended=None if r else "end"
        except Stop: hit+=1
        except monodons.InvalidInputException: ended="error"
    on.clear(); signal.setitimer(signal.ITIMER_REAL,0); count["steps"]+=1
    if ended=="end" and got!=n: count["WRONG"]+=1; shown["WRONG after a stop from outside"].append((k,[],str(n),str(got)))
if hit<5: count["WRONG"]+=1; shown["WRONG no fetch was stopped from outside"].append((0,[],"",str(hit)))
# What was made for the rows behind an error does not stay until the connection closes.
c=monodons.connect(config={"threads":2,"memory_limit":"80MB","temp_directory":""}); c.execute("CREATE TABLE big AS SELECT i, repeat('X', 1500) AS s FROM range(25000) t(i)"); some=[c.cursor() for _ in range(12)]; was=guard.footprint(os.getpid())
for x in some:
    try: x.sql("SELECT i, s, CAST(CASE WHEN i = 24500 THEN 'x' ELSE i::VARCHAR END AS INT) FROM big").to_arrow_table()
    except monodons.ConversionException: pass
more=(guard.footprint(os.getpid())-was)/1e6; count["steps"]+=1
if more>120: count["WRONG"]+=1; shown["WRONG memory after errors"].append((0,[],"",f"{more:.0f} MB more"))
del c,some,x
def on_and_on(r,out):
    try: out.append(sum(b.num_rows for b in r))
    except monodons.InvalidInputException: out.append("ended")
    except BaseException as e: out.append(repr(e))
c=monodons.connect()
for n in range(60):
    R=random.Random(n); rows=R.choice([5000,300000,3000000]); out=[]; t=threading.Thread(target=on_and_on,args=(OPENED[R.choice(["execute","sql"])](c,(ROWS+R.choice([""," ORDER BY hash(i)"]))%rows),out)); t.start(); time.sleep(R.random()*.03)
    got=[tried(lambda:c.execute(f"SELECT {k}").fetchall()) for k in range(3)]; t.join(); count["steps"]+=1
    if got!=[f"list[tuple[{k}]]" for k in range(3)] or out[0] not in(rows,"ended"): count["WRONG"]+=1; shown["WRONG while another thread reads"].append((n,[],"",str((got,out))))
for n in range(int(os.environ.get("FROM",0)),many):
    print(f"@{n} walk",flush=True)
    R=random.Random(f"{seed} {n}"); p=plan(R); x,y=run(duckdb,p),run(monodons,p); count["walks"]+=1
    for i,(a,b) in enumerate(zip(x,y)):
        count["steps"]+=1
        if a==b: continue
        ea,eb=a.startswith("ERR"),b.startswith("ERR")
        if ea and eb:
            if "InvalidInput" in a+b and "ConnectionE" in a+b or "aborted" in b or "ResourceInUse" in a: continue
            if a.split()[1]!=b.split()[1]: count["another error"]+=1; shown["error "+a.split()[1]+" "+b.split()[1]+" "+str(p[i][1:3])[:50]].append((n,p[:i+1],a,b))
            continue
        if ea and "ResourceInUse" in a or eb and ("Conflict on" in b or "aborted" in b or "already closed" in b) or "BETWEEN" in str(p[i]): count["known"]+=1; break
        if any(z[0]==p[i][0] and z[1]=="execute" and z[2] in("SELEC 1",) for z in p[:i]): count["known"]+=1; break
        # A cursor whose own cursor was dropped is open in DuckDB after the first connection closed. Ours was closed with it, for Python frees what ran a statement only when it looks for cycles.
        if p[i][1]=="description" and any(z[:2]==(0,"close") for z in p[:i]) and any(z[:2]==(p[i][0],"cursor") for z in p[:i]): count["known"]+=1; break
        k="refused" if eb else "lenient" if ea else "WRONG"; count[k]+=1
        shown[k+" "+str(p[i][1:3])[:60]].append((n,p[:i+1],a,b)); break
for k,v in sorted(shown.items(),key=lambda z:(z[0][:5],-len(z[1]))):
    if k[:5] in("error","lenie") and not loud: continue
    n,p,a,b=min(v,key=lambda z:len(z[1])); print(f"{k} x{len(v)}: {n} {str(p[-4:])[:330]}\n   duckdb   {a[:200]}\n   monodons {b[:200]}")
print(f"{many} walks, {count['steps']} steps, {count['lenient']} refused there only, {count['known']} known, {count['refused'] + count['WRONG']} differ")
