<?php

/* The sqlite driver against the fake object. Loaded by run.sh with prelude.php as auto_prepend_file,
 * so cfw_host and cfw_call are the worker's shipped helpers. */

$failures = 0;

function check(string $name, bool $ok, string $detail = ''): void
{
	global $failures;
	echo ($ok ? 'PASS ' : 'FAIL ') . $name . (!$ok && $detail !== '' ? ' :: ' . $detail : '') . "\n";
	if (!$ok) {
		$failures++;
	}
}

function thrown(callable $fn): ?PDOException
{
	try {
		$fn();
	} catch (PDOException $e) {
		return $e;
	}
	return null;
}

function says(?PDOException $e, string $needle): bool
{
	return $e !== null && str_contains($e->getMessage(), $needle);
}

$pdo = new Pdo\Sqlite('cfwsqlite::memory:', null, null, [PDO::ATTR_ERRMODE => PDO::ERRMODE_EXCEPTION]);
$pdo->exec('CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT UNIQUE, n INTEGER)');

$s = $pdo->prepare('INSERT INTO t (name, n) VALUES (?, ?)');
$s->execute(['a', 5]);
check('positional insert reports one row', $s->rowCount() === 1);
check('lastInsertId after insert', $pdo->lastInsertId() === '1', (string) $pdo->lastInsertId());

$s = $pdo->prepare('SELECT name FROM t WHERE n = :n');
$s->execute([':n' => 5]);
check('named placeholder binds', $s->fetchColumn() === 'a');

$s = $pdo->prepare('INSERT INTO t (name, n) VALUES (:name, :n)');
$s->execute([':name' => "O'Brien", ':n' => 7]);
$s = $pdo->prepare('SELECT name FROM t WHERE n = ?');
$s->execute([7]);
check('quote in a bound value round-trips', $s->fetchColumn() === "O'Brien");

$v = $pdo->query("SELECT n FROM t WHERE name = 'a'")->fetchColumn();
check('INTEGER comes back as int', $v === 5, var_export($v, true));

check('PDO::quote doubles a quote', $pdo->quote("O'Brien") === "'O''Brien'");

$pdo->beginTransaction();
$pdo->prepare('INSERT INTO t (name, n) VALUES (?, ?)')->execute(['tx1', 1]);
$seen = $pdo->query("SELECT count(*) FROM t WHERE name = 'tx1'")->fetchColumn();
check('in-transaction read sees the held write', $seen === 1, (string) $seen);
$pdo->rollBack();
$gone = $pdo->query("SELECT count(*) FROM t WHERE name = 'tx1'")->fetchColumn();
check('rollBack drops the held write', $gone === 0, (string) $gone);
check('inTransaction is false after rollBack', $pdo->inTransaction() === false);

$pdo->beginTransaction();
$pdo->prepare('INSERT INTO t (name, n) VALUES (?, ?)')->execute(['tx2', 2]);
$pdo->commit();
$kept = $pdo->query("SELECT count(*) FROM t WHERE name = 'tx2'")->fetchColumn();
check('commit replays the held write', $kept === 1, (string) $kept);

$pdo->exec('BEGIN');
$pdo->exec("INSERT INTO t (name, n) VALUES ('sql1', 3)");
check('BEGIN as SQL opens a transaction', $pdo->inTransaction() === true);
$pdo->exec('COMMIT');
$kept = $pdo->query("SELECT count(*) FROM t WHERE name = 'sql1'")->fetchColumn();
check('COMMIT as SQL replays the held write', $kept === 1 && $pdo->inTransaction() === false, (string) $kept);

$pdo->beginTransaction();
$pdo->exec("INSERT INTO t (name, n) VALUES ('sp-a', 10)");
$pdo->exec('SAVEPOINT s1');
$pdo->exec("INSERT INTO t (name, n) VALUES ('sp-b', 11)");
$pdo->exec('ROLLBACK TO SAVEPOINT s1');
$pdo->commit();
$a = $pdo->query("SELECT count(*) FROM t WHERE name = 'sp-a'")->fetchColumn();
$b = $pdo->query("SELECT count(*) FROM t WHERE name = 'sp-b'")->fetchColumn();
check('ROLLBACK TO keeps the write before the savepoint', $a === 1, (string) $a);
check('ROLLBACK TO drops the write after the savepoint', $b === 0, (string) $b);

check('commit with no transaction is refused', says(thrown(fn() => $pdo->commit()), 'no active transaction'));

$pdo->beginTransaction();
for ($i = 0; $i < 100; $i++) {
	$pdo->prepare('INSERT INTO t (name, n) VALUES (?, ?)')->execute(["bulk$i", $i]);
}
$e = thrown(fn() => $pdo->prepare('INSERT INTO t (name, n) VALUES (?, ?)')->execute(['bulk100', 100]));
check('101st write in one transaction is refused by name', says($e, 'at most 100'), $e ? $e->getMessage() : 'no exception');
$pdo->rollBack();

$e = thrown(fn() => $pdo->exec("INSERT INTO t (name, n) VALUES ('a', 1)"));
check('constraint failure is SQLSTATE 23000', $e !== null && $e->getCode() === '23000', $e ? $e->getMessage() : 'no exception');

$e = thrown(fn() => $pdo->query('SELECT * FROM missing_table'));
check('missing table is HY000', $e !== null && $e->getCode() === 'HY000', $e ? $e->getMessage() : 'no exception');

$s = $pdo->prepare('SELECT ?');
$s->bindValue(1, 'x', PDO::PARAM_LOB);
$e = thrown(fn() => $s->execute());
check('PARAM_LOB is refused', $e !== null && $e->getCode() === 'IM001', $e ? $e->getMessage() : 'no exception');

$pdo->createFunction('if', fn($c, $a, $b) => $c ? $a : $b, 3);
$v = $pdo->query("SELECT if(n > 4, 'big', 'small') FROM t WHERE name = 'a'")->fetchColumn();
check('registered if maps to iif', $v === 'big', var_export($v, true));

$pdo->createFunction('substring', fn($s, $p, $l) => substr($s, $p - 1, $l), 3);
$v = $pdo->query("SELECT substring('hello', 2, 3)")->fetchColumn();
check('registered substring maps to substr', $v === 'ell', var_export($v, true));

$pdo->createFunction('md5', 'md5', 1);
$e = thrown(fn() => $pdo->query("SELECT md5(name) FROM t WHERE name = 'a'"));
check('md5 with no built-in is refused by name', says($e, 'cannot call this PHP function'), $e ? $e->getMessage() : 'no exception');

$pdo->createFunction('concat', fn(...$xs) => implode('', $xs));
$e = thrown(fn() => $pdo->query("SELECT concat(name, 'x') FROM t WHERE name = 'a'"));
check('concat with no built-in is refused by name', says($e, 'cannot call this PHP function'), $e ? $e->getMessage() : 'no exception');

$v = $pdo->query("SELECT 'a(md5' AS s")->fetchColumn();
check('a function name inside a literal is not refused', $v === 'a(md5', var_export($v, true));

$pdo->createCollation('NOCASE_UTF8', fn($a, $b) => strcasecmp($a, $b));
$pdo->createFunction('length', 'strlen', 1);
$v = $pdo->query("SELECT length('abc')")->fetchColumn();
check('registered length maps to the built-in', (int) $v === 3, var_export($v, true));
$v = $pdo->query("SELECT 'ABC' = 'abc' COLLATE NOCASE_UTF8")->fetchColumn();
check('NOCASE_UTF8 collation maps to NOCASE', (int) $v === 1, var_export($v, true));

$e = thrown(fn() => $pdo->setAttribute(PDO::ATTR_EMULATE_PREPARES, true));
check('emulated prepares are refused', $e !== null, 'no exception');

$v = $pdo->getAttribute(PDO::ATTR_SERVER_VERSION);
check('server version comes from the object', is_string($v) && $v !== '', var_export($v, true));

$s = $pdo->prepare('SELECT 1 AS a, 2 AS a');
$s->execute();
$row = $s->fetch(PDO::FETCH_NUM);
check('duplicate column names keep both values', $row === [1, 2] && $s->columnCount() === 2, var_export($row, true) . ' columns=' . $s->columnCount());

$s = $pdo->prepare('SELECT name FROM t WHERE 0');
$s->execute();
check('empty result still reports its column name', $s->columnCount() === 1 && $s->getColumnMeta(0)['name'] === 'name', 'columns=' . $s->columnCount());
check('empty result fetches nothing', $s->fetch() === false);

echo $failures === 0 ? "0 failures\n" : "$failures failure(s)\n";
exit($failures === 0 ? 0 : 1);
