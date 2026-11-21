--TEST--
Stream errors API: fiberio socket and TLS errors honour the error_mode and error_handler context options, one error at a time
--EXTENSIONS--
fiberio
openssl
--SKIPIF--
<?php require __DIR__ . '/inc/tls.inc'; if ($r = tls_skip_reason()) die("skip $r"); ?>
--FILE--
<?php
require __DIR__ . '/inc/tls.inc';

function errors(array $errors): array
{
    // First line only: the OpenSSL error queue text differs between versions.
    return array_map(fn (StreamError $e) => [$e->code->name, strtok($e->message, "\n"), $e->terminating], $errors);
}

function probe(string $addr, string $otherCa): array
{
    $out = [];
    // A CA that did not sign the server certificate: peer verification fails.
    $ssl = ['peer_name' => 'fiberio.test', 'cafile' => $otherCa];

    $ctx = stream_context_create(['ssl' => $ssl, 'stream' => ['error_mode' => StreamErrorMode::Exception]]);
    [$r, $w] = tls_capture(function () use ($addr, $ctx) {
        try {
            return stream_socket_client("ssl://$addr", $errno, $errstr, 5, STREAM_CLIENT_CONNECT, $ctx);
        } catch (StreamException $e) {
            // fiberio reports each error on its own, so the first terminating
            // one throws; stock collects the whole call into one exception.
            return [get_class($e), errors($e->getErrors()), $e->getPrevious() === null];
        }
    });
    $out['exception'] = [$r, $w];

    $seen = [];
    $ctx = stream_context_create(['ssl' => $ssl, 'stream' => [
        'error_mode' => StreamErrorMode::Silent,
        'error_handler' => function (array $errors) use (&$seen): void {
            $seen[] = errors($errors);
        },
    ]]);
    [$r, $w] = tls_capture(fn () => stream_socket_client("ssl://$addr", $errno, $errstr, 5, STREAM_CLIENT_CONNECT, $ctx));
    $out['silent'] = [$r, $w, $seen];

    // A peer_fingerprint of the wrong length is reported as such.
    $ctx = stream_context_create(['ssl' => ['verify_peer' => false, 'peer_fingerprint' => 'abc']]);
    [$r, $w] = tls_capture(fn () => stream_socket_client("ssl://$addr", $errno, $errstr, 5, STREAM_CLIENT_CONNECT, $ctx));
    $out['fingerprint'] = [$r, $w];

    // A connect that succeeds: the hooks must not have fallen back to stock.
    $ctx = stream_context_create(['ssl' => ['verify_peer' => false, 'verify_peer_name' => false]]);
    $s = stream_socket_client("ssl://$addr", $errno, $errstr, 5, STREAM_CLIENT_CONNECT, $ctx);
    $out['type'] = stream_get_meta_data($s)['stream_type'];
    fclose($s);

    return $out;
}

$server = new TlsServer();
[, $otherCa] = tls_make_cert('other.test');

$stock = probe($server->addr, $otherCa);
FiberIo\enable(TestLoop::waiter(...));
$hooked = tls_in_fiber(fn () => probe($server->addr, $otherCa));
FiberIo\disable();

// The warnings and their texts match stock; only the grouping differs.
var_dump($hooked['fingerprint'] === $stock['fingerprint']);
var_dump($stock['type']);
array_walk_recursive($hooked, function (&$v) use ($server): void {
    if (is_string($v)) {
        $v = str_replace($server->addr, 'ADDR', $v);
    }
});
var_dump($hooked);
$server->stop();
?>
--EXPECT--
bool(true)
string(14) "tcp_socket/ssl"
array(4) {
  ["exception"]=>
  array(2) {
    [0]=>
    array(3) {
      [0]=>
      string(15) "StreamException"
      [1]=>
      array(1) {
        [0]=>
        array(3) {
          [0]=>
          string(13) "ProtocolError"
          [1]=>
          string(57) "SSL operation failed with code 1. OpenSSL Error messages:"
          [2]=>
          bool(true)
        }
      }
      [2]=>
      bool(true)
    }
    [1]=>
    array(0) {
    }
  }
  ["silent"]=>
  array(3) {
    [0]=>
    bool(false)
    [1]=>
    array(1) {
      [0]=>
      string(71) "stream_socket_client(): Unable to connect to ssl://ADDR (Unknown error)"
    }
    [2]=>
    array(2) {
      [0]=>
      array(1) {
        [0]=>
        array(3) {
          [0]=>
          string(13) "ProtocolError"
          [1]=>
          string(57) "SSL operation failed with code 1. OpenSSL Error messages:"
          [2]=>
          bool(true)
        }
      }
      [1]=>
      array(1) {
        [0]=>
        array(3) {
          [0]=>
          string(13) "ProtocolError"
          [1]=>
          string(23) "Failed to enable crypto"
          [2]=>
          bool(true)
        }
      }
    }
  }
  ["fingerprint"]=>
  array(2) {
    [0]=>
    bool(false)
    [1]=>
    array(3) {
      [0]=>
      string(80) "stream_socket_client(): peer_fingerprint length doesn't match a md5 or sha1 hash"
      [1]=>
      string(47) "stream_socket_client(): Failed to enable crypto"
      [2]=>
      string(71) "stream_socket_client(): Unable to connect to ssl://ADDR (Unknown error)"
    }
  }
  ["type"]=>
  string(18) "tcp_socket/fiberio"
}
