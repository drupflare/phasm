<?php

/* Prints one JSON line per case. Run once with ENGINE=mysql (real pdo_mysql against a MySQL server)
 * and once with ENGINE=cfw (pdo_cfwmysql over the fake bridge), then diff the two outputs.
 * Cases avoid NUL in round trips, because the fake bridge runs on SQLite. */

$engine = getenv('ENGINE') ?: 'mysql';

if ($engine === 'mysql') {
	$pdo = new PDO('mysql:host=' . (getenv('MYSQL_HOST') ?: 'mysql') . ';dbname=d;charset=utf8mb4',
		'root', 'root', [PDO::ATTR_ERRMODE => PDO::ERRMODE_EXCEPTION, PDO::ATTR_EMULATE_PREPARES => true,
			PDO::ATTR_STRINGIFY_FETCHES => true, Pdo\Mysql::ATTR_FOUND_ROWS => true]);
	$ddl = 'CREATE TABLE t (id INT PRIMARY KEY AUTO_INCREMENT, s VARCHAR(64), n INT)';
} else {
	require '/t/prelude.php';
	$pdo = new Pdo\Mysql('mysql:host=do.invalid;dbname=d;charset=utf8mb4', 'u', 'p',
		[PDO::ATTR_ERRMODE => PDO::ERRMODE_EXCEPTION, PDO::ATTR_EMULATE_PREPARES => true,
			PDO::ATTR_STRINGIFY_FETCHES => true, Pdo\Mysql::ATTR_FOUND_ROWS => true]);
	$ddl = 'CREATE TABLE t (id INTEGER PRIMARY KEY AUTOINCREMENT, s TEXT, n INTEGER)';
}

function emit(string $name, $value): void
{
	echo json_encode(['case' => $name, 'value' => $value], JSON_UNESCAPED_SLASHES | JSON_UNESCAPED_UNICODE), "\n";
}

function attempt(callable $fn)
{
	try {
		return ['ok' => $fn()];
	} catch (PDOException $e) {
		return ['error' => array_slice($e->errorInfo, 0, 2)];
	}
}

$bytes = [];
for ($c = 1; $c < 128; $c++) {
	$bytes[] = chr($c);
}
$multi = ["caf\u{e9}", "\u{65e5}\u{672c}", "emoji \u{1f600}", "a'b\"c\\d", "line\nbreak\r\ntab\there", "\x1a"];
foreach (array_merge($bytes, $multi) as $i => $s) {
	emit("quote $i", $pdo->quote($s));
}

foreach (['', 'plain', "it's", 'back\\slash', "a\nb", '50% _x', '0x41', "\u{e9}t\u{e9}"] as $i => $s) {
	$st = $pdo->prepare('SELECT ? AS v');
	$st->execute([$s]);
	emit("round trip $i", $st->fetchColumn());
}

$st = $pdo->prepare('SELECT :i AS i, :n AS n, :z AS z');
$st->bindValue(':i', 42, PDO::PARAM_INT);
$st->bindValue(':n', -7, PDO::PARAM_INT);
$st->bindValue(':z', null, PDO::PARAM_NULL);
$st->execute();
emit('int and null binds', $st->fetch(PDO::FETCH_ASSOC));

emit('literal row', $pdo->query("SELECT 1 AS a, 'x' AS b, NULL AS c, 2.5 AS d")->fetch(PDO::FETCH_ASSOC));
emit('empty result column count', $pdo->query('SELECT 1 AS p, 2 AS q LIMIT 0')->columnCount());
emit('missing table', attempt(fn () => $pdo->query('SELECT * FROM nope_missing')));
emit('syntax error', attempt(fn () => $pdo->query('SELEC 1')));

$pdo->exec('DROP TABLE IF EXISTS t');
$pdo->exec($ddl);
$ins = $pdo->prepare('INSERT INTO t (s, n) VALUES (?, ?)');
$ins->execute(["it's", 5]);
emit('insert rowCount', $ins->rowCount());
emit('insert lastInsertId', $pdo->lastInsertId());
$ins->execute(['second', 6]);
emit('second lastInsertId', $pdo->lastInsertId());
$upd = $pdo->prepare('UPDATE t SET n = n + 0 WHERE id = ?');
$upd->execute([1]);
emit('update rowCount with found rows', $upd->rowCount());
emit('read back', $pdo->query('SELECT id, s, n FROM t ORDER BY id')->fetchAll(PDO::FETCH_ASSOC));
emit('count is a string', $pdo->query('SELECT COUNT(*) FROM t')->fetchColumn());
