<?php

/* Run by tools/test-pdo-cfwmysql.sh with pdo_cfwmysql loaded and the fake bridge required first. */

$failed = 0;
$passed = 0;

function check(string $name, bool $ok, string $detail = ''): void
{
	global $failed, $passed;
	if ($ok) {
		$passed++;
		echo "PASS $name\n";
		return;
	}
	$failed++;
	echo "FAIL $name" . ($detail === '' ? '' : " :: $detail") . "\n";
}

function throws_pdo(callable $fn): ?PDOException
{
	try {
		$fn();
	} catch (PDOException $e) {
		return $e;
	}
	return null;
}

$pdo = new Pdo\Mysql(
	'mysql:host=do.invalid;port=3306;charset=utf8mb4;dbname=drupal',
	'user',
	'secret',
	[PDO::ATTR_ERRMODE => PDO::ERRMODE_EXCEPTION, PDO::ATTR_EMULATE_PREPARES => true,
		PDO::ATTR_STRINGIFY_FETCHES => true, Pdo\Mysql::ATTR_FOUND_ROWS => true,
		Pdo\Mysql::ATTR_MULTI_STATEMENTS => false, Pdo\Mysql::ATTR_USE_BUFFERED_QUERY => true]
);

check('connects as Pdo\Mysql', $pdo instanceof Pdo\Mysql);
check('driver name is mysql', $pdo->getAttribute(PDO::ATTR_DRIVER_NAME) === 'mysql');
check('driver is listed', in_array('mysql', PDO::getAvailableDrivers(), true));
check('server version is the bridge version', $pdo->getAttribute(PDO::ATTR_SERVER_VERSION) === '8.0.17-drupflare');
check('ATTR_FOUND_ROWS is 1004', Pdo\Mysql::ATTR_FOUND_ROWS === 1004);
check('ATTR_MULTI_STATEMENTS is 1012', Pdo\Mysql::ATTR_MULTI_STATEMENTS === 1012);
check('ATTR_LOCAL_INFILE_DIRECTORY is 1014', Pdo\Mysql::ATTR_LOCAL_INFILE_DIRECTORY === 1014);

$row = $pdo->query("SELECT 1 AS a, 'x' AS b, NULL AS c")->fetch(PDO::FETCH_ASSOC);
check('ints come back as strings', $row['a'] === '1', var_export($row, true));
check('strings come back as strings', $row['b'] === 'x');
check('NULL stays NULL', $row['c'] === null);

check('quote escapes like MySQL', $pdo->quote("a'b\\c\n\r\x1a\"") === "'a\\'b\\\\c\\n\\r\\Z\\\"'",
	$pdo->quote("a'b\\c\n\r\x1a\""));
check('quote of an empty string', $pdo->quote('') === "''");
check('quote refuses PARAM_LOB with a named error',
	throws_pdo(fn () => $pdo->quote('abc', PDO::PARAM_LOB)) instanceof PDOException);

$pdo->exec('CREATE TABLE t (id INTEGER PRIMARY KEY AUTOINCREMENT, s TEXT)');
$insert = $pdo->prepare('INSERT INTO t (s) VALUES (:s)');
$insert->bindValue(':s', "it's a \\test\n", PDO::PARAM_STR);
$insert->execute();
check('rowCount of an insert is 1', $insert->rowCount() === 1);
check('lastInsertId after an insert', $pdo->lastInsertId() === '1');

$select = $pdo->prepare('SELECT id, s FROM t WHERE s = ?');
$select->execute(["it's a \\test\n"]);
$found = $select->fetchAll(PDO::FETCH_ASSOC);
check('escaped bound value round-trips', count($found) === 1 && $found[0]['s'] === "it's a \\test\n",
	var_export($found, true));
check('rowCount of a read is the row count', $select->rowCount() === 1);

$byId = $pdo->prepare('SELECT s FROM t WHERE id = :id');
$byId->bindValue(':id', 1, PDO::PARAM_INT);
$byId->execute();
check('named int placeholder', $byId->fetchColumn() === "it's a \\test\n");

$columns = $pdo->query('SELECT 1 AS first, 2 AS second');
check('column meta name', $columns->getColumnMeta(1)['name'] === 'second');
check('column count', $columns->columnCount() === 2);
check('nextRowset is false', $columns->nextRowset() === false);
$columns->closeCursor();

$e = throws_pdo(fn () => $pdo->query('SELECT * FROM missing_table'));
check('missing table throws PDOException', $e instanceof PDOException);
check('missing table sqlstate', $e !== null && $e->errorInfo[0] === '42S02', $e ? var_export($e->errorInfo, true) : 'no exception');
check('missing table native code', $e !== null && $e->errorInfo[1] === 1146);

$lob = $pdo->prepare('SELECT ?');
$lob->bindValue(1, 'abc', PDO::PARAM_LOB);
check('PARAM_LOB bind is refused on execute with IM001',
	$lob->execute() === false && $lob->errorInfo()[0] === 'IM001', var_export($lob->errorInfo(), true));

$pdo->beginTransaction();
check('inTransaction inside begin', $pdo->inTransaction() === true);
$pdo->exec("INSERT INTO t (s) VALUES ('rolled back')");
$pdo->rollBack();
check('inTransaction after rollback', $pdo->inTransaction() === false);
$count = $pdo->query("SELECT COUNT(*) FROM t WHERE s = 'rolled back'")->fetchColumn();
check('rollback discards the insert', $count === '0', "count=$count");

$pdo->beginTransaction();
$pdo->exec("INSERT INTO t (s) VALUES ('kept')");
$pdo->commit();
check('commit keeps the insert', $pdo->query("SELECT COUNT(*) FROM t WHERE s = 'kept'")->fetchColumn() === '1');

$pdo->setAttribute(PDO::ATTR_DEFAULT_FETCH_MODE, PDO::FETCH_NUM);
check('default fetch mode applies', array_keys($pdo->query('SELECT 1 AS a')->fetch()) === [0]);
$pdo->setAttribute(PDO::ATTR_DEFAULT_FETCH_MODE, PDO::FETCH_ASSOC);
check('emulated prepares cannot be turned off', $pdo->setAttribute(PDO::ATTR_EMULATE_PREPARES, false) === false);

$stmt = $pdo->query('SELECT 1');
check('statement attributes are refused',
	throws_pdo(fn () => $stmt->setAttribute(PDO::ATTR_CURSOR, PDO::CURSOR_SCROLL)) instanceof PDOException);
check('scrollable fetch is refused',
	throws_pdo(fn () => $pdo->query('SELECT 1')->fetch(PDO::FETCH_ASSOC, PDO::FETCH_ORI_PRIOR)) instanceof PDOException);

check('persistent connections are refused', throws_pdo(fn () => new Pdo\Mysql(
	'mysql:host=do.invalid;dbname=drupal', 'u', 'p', [PDO::ATTR_PERSISTENT => true])) instanceof PDOException);

echo "\n$passed passed, $failed failed\n";
exit($failed === 0 ? 0 : 1);
