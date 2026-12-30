<?php
// differential test: cfwlink_slices against the preg_* and base64 functions it replaces.
// Run once with the originals, and once with them removed by disable_functions, where the
// reference becomes the cfw_orig_* copy. The two DIGEST lines must match.

$P = function_exists('preg_match') ? 'preg_match' : 'cfw_orig_preg_match';
$PA = function_exists('preg_match_all') ? 'preg_match_all' : 'cfw_orig_preg_match_all';
$PS = function_exists('preg_split') ? 'preg_split' : 'cfw_orig_preg_split';
$PR = function_exists('preg_replace') ? 'preg_replace' : 'cfw_orig_preg_replace';
$PLE = function_exists('preg_last_error') ? 'preg_last_error' : 'cfw_orig_preg_last_error';
$PLM = function_exists('preg_last_error_msg') ? 'preg_last_error_msg' : 'cfw_orig_preg_last_error_msg';
$B64 = function_exists('base64_decode') ? 'base64_decode' : 'cfw_orig_base64_decode';

$mode = $P === 'preg_match' ? 'original' : 'disabled';
$fails = 0;
$cases = 0;
$acc = '';

function check(string $label, $ref, $mine): void {
	global $fails;
	if (serialize($ref) !== serialize($mine)) {
		$fails++;
		if ($fails <= 10) {
			fwrite(STDERR, "MISMATCH $label\n  ref:  " . serialize($ref) . "\n  mine: " . serialize($mine) . "\n");
		}
	}
}

// group names by index, from a pattern-order result: a string key precedes its index key
function names_of(array $r): array {
	$names = [];
	$pending = null;
	foreach ($r as $k => $_) {
		if (is_string($k)) {
			$pending = $k;
		} else {
			$names[$k] = $pending;
			$pending = null;
		}
	}
	return $names;
}

// packs the first $m matches of a pattern-order result as int32 (start, end) pairs
function pack_po(array $po, int $g, int $m): string {
	$ints = [];
	for ($i = 0; $i < $m; $i++) {
		for ($j = 0; $j < $g; $j++) {
			$cell = $po[$j][$i];
			if ($cell[0] === null) {
				$ints[] = -1;
				$ints[] = -1;
			} else {
				$ints[] = $cell[1];
				$ints[] = $cell[1] + strlen($cell[0]);
			}
		}
	}
	return pack('l*', ...$ints);
}

mt_srand(20261230);
$alpha = ['a', 'b', 'c', 'd', 'x', 'y', ' ', ',', ';', '1', '-', '_', "\n", "\xff", "\x00", 'A'];
$pats = [
	'/a(b)?(c)?/', '/(?<x>a)|(?<y>b)/', '/(\w+)\s*(?<num>\d*)/', '/x*/', '/(a)(?:(b)|c)(d)?/',
	'/\b/', '/[,;]\s*/', '/(,)(;)?/', '/(?<n>x)?y/', '/(a)?(b)?(c)?/', '/(?<q>[a-c]+)(?<r>d)?/',
	'/(?=a)/', '/^/m',
];

$subjects = [''];
for ($i = 0; $i < 400; $i++) {
	$s = '';
	$len = mt_rand(0, 40);
	for ($j = 0; $j < $len; $j++) {
		$s .= $alpha[mt_rand(0, count($alpha) - 1)];
	}
	$subjects[] = $s;
}
$subjects[] = str_repeat('ab,', 200);

foreach ($pats as $pat) {
	foreach ($subjects as $si => $s) {
		$po = [];
		$PA($pat, $s, $po, PREG_PATTERN_ORDER | PREG_UNMATCHED_AS_NULL | PREG_OFFSET_CAPTURE);
		$names = names_of($po);
		$G = count($names);
		$M = count($po[0]);
		$all = pack_po($po, $G, $M);

		foreach ([0, 256, 512, 768] as $fl) {
			$o = [];
			$r = $P($pat, $s, $o, $fl);
			check("match $pat #$si fl=$fl", $o, cfwlink_slices($s, pack_po($po, $G, $r ? 1 : 0), $names, $fl, 0));
			$acc .= serialize($o);
			$cases++;
		}

		foreach ([0, 1, 2, 257, 258, 513, 514, 769, 770] as $fl) {
			$o = [];
			$PA($pat, $s, $o, $fl);
			check("match_all $pat #$si fl=$fl", $o, cfwlink_slices($s, $all, $names, $fl, 1));
			$acc .= serialize($o);
			$cases++;
		}

		foreach ([-1, 0, 1, 2, 3] as $lim) {
			foreach ([0, 1, 2, 4, 3, 5, 6, 7] as $fl) {
				$o = $PS($pat, $s, $lim, $fl);
				check("split $pat #$si lim=$lim fl=$fl", $o, cfwlink_slices($s, $all, $names, $fl, 2, $lim));
				$acc .= serialize($o);
				$cases++;
			}
		}

		if ($si < 120) {
			$acc .= serialize($PR($pat, 'X$1', $s));
		}
	}
}

$b64alpha = str_split("ABCDab01+/=- \n!");
for ($i = 0; $i < 300; $i++) {
	$x = '';
	$len = mt_rand(0, 30);
	for ($j = 0; $j < $len; $j++) {
		$x .= $b64alpha[mt_rand(0, count($b64alpha) - 1)];
	}
	foreach ([false, true] as $strict) {
		$acc .= serialize($B64($x, $strict));
		$cases++;
	}
}
foreach (['', 'YQ==', 'YWI=', 'YWJj', 'YQ', 'Y Q==', "YQ\n==", '!!!', 'YWJj ZA=='] as $x) {
	foreach ([false, true] as $strict) {
		$acc .= serialize($B64($x, $strict));
	}
}

$acc .= serialize([$PLE(), $PLM()]);

// the link's own contract: address and length, a zero-filled new string, and the argument checks
[$addr, $len] = cfwlink_addr('hello');
check('addr length', 5, $len);
check('addr nonzero', true, $addr > 0);
check('new zero fill', "\0\0\0\0", cfwlink_new(4));
check('new empty', '', cfwlink_new(0));
check('slices bad length', null, cfwlink_slices('abc', 'x', [null], 0, 0));
check('slices reversed pair', null, cfwlink_slices('abc', pack('l*', 2, 1), [null], 0, 0));
check('slices past end', null, cfwlink_slices('abc', pack('l*', 0, 9), [null], 0, 0));
check('slices unmatched whole match', null, cfwlink_slices('abc', pack('l*', 0, 1, -1, -1), [null], 0, 1));
check('split unmatched later match', null, cfwlink_slices('abc', pack('l*', 0, 1, -1, -1), [null], 0, 2));
check('split matches out of order', null, cfwlink_slices('abcd', pack('l*', 2, 3, 0, 1), [null], 0, 2));
check('slices bad names', null, cfwlink_slices('abc', pack('l*', 0, 1), ['x' => 1], 0, 0));
try {
	cfwlink_new(-1);
	$fails++;
	fwrite(STDERR, "MISMATCH new(-1) did not throw\n");
} catch (ValueError $e) {
}

echo "mode=$mode fn_preg_match=" . (function_exists('preg_match') ? 'yes' : 'no')
	. " cfw_orig_preg_match=" . (function_exists('cfw_orig_preg_match') ? 'yes' : 'no')
	. " cases=$cases fails=$fails\n";
echo 'DIGEST ' . hash('sha256', $acc) . "\n";
exit($fails ? 1 : 0);
