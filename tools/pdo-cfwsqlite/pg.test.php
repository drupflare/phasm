<?php

/* The pgsql driver against the fake cfwPgExec. Loaded by run.sh with prelude.php as auto_prepend_file. */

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

$pdo = new PDO('cfwpgsql:host=unused;dbname=drupflare', null, null, [PDO::ATTR_ERRMODE => PDO::ERRMODE_EXCEPTION]);
$pdo->exec('CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT UNIQUE, n INTEGER)');

$s = $pdo->prepare('INSERT INTO t (name, n) VALUES (?, ?)');
$s->execute(['a', 5]);
check('insert reports the tag count', $s->rowCount() === 1, (string) $s->rowCount());

$s = $pdo->prepare('SELECT name, n FROM t WHERE n = :n');
$s->execute([':n' => 5]);
$row = $s->fetch(PDO::FETCH_ASSOC);
check('named placeholder binds and the row comes back', $row === ['name' => 'a', 'n' => '5'], json_encode($row));

$v = $pdo->query("SELECT name FROM t WHERE name = 'a'")->fetchColumn();
check('query returns the text value', $v === 'a', var_export($v, true));

$v = $pdo->query('SELECT NULL AS x')->fetchColumn();
check('NULL comes back as NULL', $v === null, var_export($v, true));

$pdo->beginTransaction();
$pdo->prepare('INSERT INTO t (name, n) VALUES (?, ?)')->execute(['tx1', 1]);
$pdo->rollBack();
$v = $pdo->query("SELECT count(*) FROM t WHERE name = 'tx1'")->fetchColumn();
check('rollBack discards the write', $v === '0', var_export($v, true));

$e = thrown(fn() => $pdo->exec("INSERT INTO t (name, n) VALUES ('a', 9)"));
check('unique violation carries its SQLSTATE', $e !== null && $e->getCode() === '23000', $e ? $e->getMessage() : 'no exception');

$v = $pdo->quote("O'Brien");
check('PDO::quote doubles a quote and keeps backslashes', $v === "'O''Brien'" && $pdo->quote('a\\b') === "'a\\b'", $v);

$e = thrown(fn() => $pdo->lastInsertId());
check('lastInsertId without a sequence name is refused', $e !== null && $e->getCode() === 'IM001', $e ? $e->getMessage() : 'no exception');

echo $failures === 0 ? "0 failures\n" : "$failures failure(s)\n";
exit($failures === 0 ? 0 : 1);
