--TEST--
Io\Poll: StreamPollHandle accepts fiberio tcp, unix and TLS streams as it accepts stock ones
--EXTENSIONS--
fiberio
openssl
--SKIPIF--
<?php require __DIR__ . '/inc/tls.inc'; if ($r = tls_skip_reason()) die("skip $r"); ?>
--FILE--
<?php
require __DIR__ . '/inc/tls.inc';

function events(Io\Poll\Watcher $w): array
{
    return array_map(fn (Io\Poll\Event $e) => $e->name, $w->getTriggeredEvents());
}

function poll_one($stream, Io\Poll\Event $event): array
{
    // One context per stream: wait() returns as soon as any watcher fires.
    $poll = new Io\Poll\Context(Io\Poll\Backend::Poll);
    try {
        $w = $poll->add(new StreamPollHandle($stream), [$event]);
    } catch (Throwable $e) {
        return [get_class($e) . ': ' . $e->getMessage()];
    }
    $poll->wait(Time\Duration::fromSeconds(2, 0));

    return events($w);
}

function poll_pair($a, $b): array
{
    return ['a' => poll_one($a, Io\Poll\Event::Read), 'b' => poll_one($b, Io\Poll\Event::Write)];
}

function probe(string $tlsAddr, string $ca): array
{
    $out = [];

    $srv = stream_socket_server('tcp://127.0.0.1:0');
    $c = stream_socket_client('tcp://' . stream_socket_get_name($srv, false), $errno, $errstr, 1);
    $a = stream_socket_accept($srv, 1);
    fwrite($c, "x");
    $out['tcp'] = poll_pair($a, $c);
    fclose($a);
    fclose($c);
    fclose($srv);

    $path = sys_get_temp_dir() . '/fiberio-223-' . getmypid() . '.sock';
    @unlink($path);
    $srv = stream_socket_server("unix://$path");
    $c = stream_socket_client("unix://$path", $errno, $errstr, 1);
    $a = stream_socket_accept($srv, 1);
    fwrite($c, "x");
    $out['unix'] = poll_pair($a, $c);
    fclose($a);
    fclose($c);
    fclose($srv);
    @unlink($path);

    $ctx = stream_context_create(['ssl' => ['cafile' => $ca, 'peer_name' => 'fiberio.test']]);
    $s = stream_socket_client("ssl://$tlsAddr", $errno, $errstr, 5, STREAM_CLIENT_CONNECT, $ctx);
    fwrite($s, "PING p\n");
    $out['tls'] = [poll_one($s, Io\Poll\Event::Read), trim(fgets($s))];
    fclose($s);

    return $out;
}

$server = new TlsServer();
[, $ca] = tls_make_cert();

$stock = probe($server->addr, $ca);
FiberIo\enable(TestLoop::waiter(...));
$hooked = tls_in_fiber(fn () => probe($server->addr, $ca));
FiberIo\disable();

var_dump($hooked === $stock);
var_dump($hooked);
$server->stop();
?>
--EXPECT--
bool(true)
array(3) {
  ["tcp"]=>
  array(2) {
    ["a"]=>
    array(1) {
      [0]=>
      string(4) "Read"
    }
    ["b"]=>
    array(1) {
      [0]=>
      string(5) "Write"
    }
  }
  ["unix"]=>
  array(2) {
    ["a"]=>
    array(1) {
      [0]=>
      string(4) "Read"
    }
    ["b"]=>
    array(1) {
      [0]=>
      string(5) "Write"
    }
  }
  ["tls"]=>
  array(2) {
    [0]=>
    array(1) {
      [0]=>
      string(4) "Read"
    }
    [1]=>
    string(6) "pong:p"
  }
}
