import 'dart:async';
import 'dart:convert';
import 'dart:io';

/// Lance et supervise le process C++ `receiver_app`.
///
/// Équivalent headless de `lib/services/receiver_manager.dart` du helper Flutter :
/// start / stop / suspend (SIGSTOP) / resume (SIGCONT), avec redémarrage
/// automatique si le process meurt sans qu'on le lui ait demandé.
class ReceiverManager {
  ReceiverManager({
    required this.executablePath,
    this.debugMode = true,
    this.extraArgs = const <String>[],
  });

  final String executablePath;
  final bool debugMode;
  final List<String> extraArgs;

  Process? _process;
  Process? _blank; // `receiver_app --blank` : tient la dalle éteinte pendant la veille
  bool _suspended = false;
  bool _stopping = false;
  Timer? _restartTimer;

  bool get isRunning => _process != null;
  bool get isSuspended => _suspended;

  Future<void> start() async {
    _restartTimer?.cancel();
    await stop();
    _stopping = false;

    if (!File(executablePath).existsSync()) {
      stderr.writeln('❌ Exécutable receiver introuvable : $executablePath');
      return;
    }

    final args = <String>[
      if (debugMode) '--debug',
      ...extraArgs,
    ];

    try {
      _process = await Process.start(executablePath, args);
      _suspended = false;
      stdout.writeln(
          '✅ Receiver lancé (PID ${_process!.pid}) : $executablePath ${args.join(' ')}');

      _pipe(_process!.stdout, '[recv] ', stdout);
      _pipe(_process!.stderr, '[recv!] ', stderr);

      unawaited(_process!.exitCode.then((code) {
        stdout.writeln('🛑 Receiver terminé (code $code)');
        final wasIntentional = _stopping;
        _process = null;
        _suspended = false;
        if (!wasIntentional) {
          stdout.writeln('↻ Redémarrage du receiver dans 2 s…');
          _restartTimer = Timer(const Duration(seconds: 2), () {
            if (_process == null) start();
          });
        }
      }));
    } catch (e) {
      stderr.writeln('❌ Lancement receiver impossible : $e');
    }
  }

  Future<void> stop() async {
    _restartTimer?.cancel();
    final p = _process;
    if (p == null) return;
    _stopping = true;

    // Un process stoppé (SIGSTOP) ne traitera pas SIGTERM : on le réveille d'abord.
    if (_suspended) {
      p.kill(ProcessSignal.sigcont);
      _suspended = false;
    }

    stdout.writeln('… Arrêt du receiver (SIGTERM)');
    p.kill(ProcessSignal.sigterm);
    try {
      await p.exitCode.timeout(const Duration(seconds: 2));
      stdout.writeln('✅ Receiver arrêté proprement');
    } on TimeoutException {
      stdout.writeln('⚠️ Timeout → SIGKILL (libération du port UDP)');
      p.kill(ProcessSignal.sigkill);
      await p.exitCode;
    }
    _process = null;
    _suspended = false;
  }

  /// Veille d'une dalle tuilée : lance `receiver_app --blank`, qui éteint les tuiles en gardant
  /// le DRM master. Sans lui, le noyau rallume la console dès que la seconde tuile se
  /// ré-annonce (hotplug) après l'extinction.
  ///
  /// Retourne `false` si ce n'est pas possible (dalle non tuilée, binaire sans `--blank`...) :
  /// l'appelant éteint alors par `fbN/blank`, comme avant. À appeler receiver arrêté.
  Future<bool> startBlank() async {
    await stopBlank();
    if (!File(executablePath).existsSync()) return false;
    try {
      final p = await Process.start(
          executablePath, ['--blank', if (debugMode) '--debug']);
      _blank = p;
      _pipe(p.stdout, '[blank] ', stdout);
      _pipe(p.stderr, '[blank!] ', stderr);
      final early = await Future.any<int?>([
        p.exitCode,
        Future<int?>.delayed(const Duration(milliseconds: 1500), () => null),
      ]);
      if (early != null) {
        // Sorti tout de suite : pas de dalle tuilée (code 2) ou extinction refusée.
        stdout.writeln('ℹ️ receiver --blank indisponible (code $early) : repli fbN/blank');
        _blank = null;
        return false;
      }
      stdout.writeln('🌙 Dalle tenue éteinte (receiver --blank, PID ${p.pid})');
      unawaited(p.exitCode.then((_) {
        if (identical(_blank, p)) _blank = null;
      }));
      return true;
    } catch (e) {
      stderr.writeln('⚠️ Lancement receiver --blank impossible : $e');
      _blank = null;
      return false;
    }
  }

  /// Arrête `--blank` s'il tourne (réveil, ou arrêt du helper).
  Future<void> stopBlank() async {
    final p = _blank;
    if (p == null) return;
    _blank = null;
    p.kill(ProcessSignal.sigterm);
    try {
      await p.exitCode.timeout(const Duration(seconds: 2));
    } on TimeoutException {
      p.kill(ProcessSignal.sigkill);
      await p.exitCode;
    }
  }

  void suspend() {
    final p = _process;
    if (p != null && !_suspended) {
      stdout.writeln('⏸️  Receiver en pause (SIGSTOP)');
      p.kill(ProcessSignal.sigstop);
      _suspended = true;
    }
  }

  Future<void> resume() async {
    final p = _process;
    if (p == null) {
      await start();
      return;
    }
    if (_suspended) {
      stdout.writeln('▶️  Reprise du receiver (SIGCONT)');
      p.kill(ProcessSignal.sigcont);
      _suspended = false;
    }
  }

  void _pipe(Stream<List<int>> src, String prefix, IOSink dst) {
    src
        .transform(const Utf8Decoder(allowMalformed: true))
        .transform(const LineSplitter())
        .listen((line) {
      if (line.trim().isNotEmpty) dst.writeln('$prefix$line');
    });
  }
}
