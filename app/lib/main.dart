// Patient Monitor companion app (Android).
//
// - Home screen: list of devices. Each device has its own password (the device's API key).
// - Device page (opens only after the right password): heart rate and SpO2 in two boxes,
//   photo on demand, and an SOS button that also records up to 60 seconds of video.
// - Educational prototype. Not a medical device.

import 'dart:async';
import 'dart:convert';
import 'dart:io';
import 'dart:typed_data';

import 'package:flutter/material.dart';
import 'package:http/http.dart' as http;
import 'package:path_provider/path_provider.dart';
import 'package:share_plus/share_plus.dart';
import 'package:shared_preferences/shared_preferences.dart';
import 'package:wakelock_plus/wakelock_plus.dart';

// ===================== Colors: calm dark theme, high contrast =====================
const Color kBg = Color(0xFF121417);
const Color kSurface = Color(0xFF1C1F24);
const Color kText = Color(0xFFE8EAED);
const Color kTextDim = Color(0xFFA9B0B8);
const Color kHrCard = Color(0xFF1B3A57); // heart rate: deep blue
const Color kHrLabel = Color(0xFFBBD7F2);
const Color kSpo2Card = Color(0xFF5C3B14); // oxygen: deep amber-brown
const Color kSpo2Label = Color(0xFFF0D3A8);
const Color kSos = Color(0xFFB3261E);
const Color kWarn = Color(0xFFFFD79A);
const Color kAlertBorder = Color(0xFFFFB4AB);

// ===================== Settings =====================
const int kStreamPort = 81;
const Duration kRecordMax = Duration(seconds: 60);
const int kMaxClipBytes = 70 * 1024 * 1024; // stop early if the clip gets this big
const Duration kPollEvery = Duration(seconds: 3);

void main() => runApp(const MonitorApp());

class _NoTransitions extends PageTransitionsBuilder {
  const _NoTransitions();

  @override
  Widget buildTransitions<T>(
    PageRoute<T> route,
    BuildContext context,
    Animation<double> animation,
    Animation<double> secondaryAnimation,
    Widget child,
  ) {
    return child;
  }
}

class MonitorApp extends StatelessWidget {
  const MonitorApp({super.key});

  @override
  Widget build(BuildContext context) {
    return MaterialApp(
      title: 'مراقب المريض',
      debugShowCheckedModeBanner: false,
      theme: ThemeData(
        useMaterial3: true,
        brightness: Brightness.dark,
        colorScheme: const ColorScheme.dark(
          primary: Color(0xFF8AB4F8),
          onPrimary: Color(0xFF0B1B2B),
          secondary: Color(0xFF8AB4F8),
          surface: kSurface,
          onSurface: kText,
          error: Color(0xFFF2B8B5),
        ),
        scaffoldBackgroundColor: kBg,
        appBarTheme: const AppBarTheme(
          backgroundColor: kBg,
          foregroundColor: kText,
          elevation: 0,
          centerTitle: true,
        ),
        pageTransitionsTheme: const PageTransitionsTheme(
          builders: <TargetPlatform, PageTransitionsBuilder>{
            TargetPlatform.android: _NoTransitions(),
            TargetPlatform.iOS: _NoTransitions(),
          },
        ),
      ),
      builder: (context, child) => Directionality(
        textDirection: TextDirection.rtl,
        child: child ?? const SizedBox.shrink(),
      ),
      home: const DevicesPage(),
    );
  }
}

// ===================== Data =====================
class DeviceInfo {
  final String id;
  final String name;
  final String host;

  const DeviceInfo({required this.id, required this.name, required this.host});

  Map<String, dynamic> toJson() => {'id': id, 'name': name, 'host': host};

  factory DeviceInfo.fromJson(Map<String, dynamic> j) => DeviceInfo(
        id: j['id'] as String,
        name: j['name'] as String,
        host: j['host'] as String,
      );
}

// Only names and addresses are stored. Passwords are NEVER stored by the app.
class DeviceStore {
  static const String _key = 'devices_v1';

  static Future<List<DeviceInfo>> load() async {
    final prefs = await SharedPreferences.getInstance();
    final raw = prefs.getString(_key);
    if (raw == null) return <DeviceInfo>[];
    try {
      final list = jsonDecode(raw) as List<dynamic>;
      return list
          .map((e) => DeviceInfo.fromJson(e as Map<String, dynamic>))
          .toList();
    } catch (_) {
      return <DeviceInfo>[];
    }
  }

  static Future<void> save(List<DeviceInfo> devices) async {
    final prefs = await SharedPreferences.getInstance();
    await prefs.setString(
      _key,
      jsonEncode(devices.map((d) => d.toJson()).toList()),
    );
  }
}

class ApiException implements Exception {
  final int code;
  const ApiException(this.code);

  String get userMessage {
    switch (code) {
      case 401:
        return 'كلمة السر غير صحيحة.';
      case 429:
        return 'محاولات خاطئة كثيرة. انتظر دقيقة ثم حاول مرة أخرى.';
      case 503:
        return 'الخدمة مشغولة أو الكاميرا متوقفة.';
      default:
        return 'رد غير متوقع من الجهاز (رمز $code).';
    }
  }
}

class StatusData {
  final bool demo;
  final bool sensorOk;
  final bool finger;
  final bool hrValid;
  final bool spo2Valid;
  final bool camera;
  final bool sosPending;
  final int hr;
  final int spo2;
  final int ageS;
  final int rssi;
  final int minHr;
  final int maxHr;
  final int minSpo2;
  final String name;

  const StatusData({
    required this.demo,
    required this.sensorOk,
    required this.finger,
    required this.hrValid,
    required this.spo2Valid,
    required this.camera,
    required this.sosPending,
    required this.hr,
    required this.spo2,
    required this.ageS,
    required this.rssi,
    required this.minHr,
    required this.maxHr,
    required this.minSpo2,
    required this.name,
  });

  factory StatusData.fromJson(Map<String, dynamic> j) {
    bool b(String k) => j[k] == true;
    int i(String k, int d) {
      final v = j[k];
      return v is num ? v.toInt() : d;
    }

    return StatusData(
      demo: b('demo'),
      sensorOk: b('sensor_ok'),
      finger: b('finger'),
      hrValid: b('hr_valid'),
      spo2Valid: b('spo2_valid'),
      camera: b('camera'),
      sosPending: b('sos_pending'),
      hr: i('hr', 0),
      spo2: i('spo2', 0),
      ageS: i('age_s', 0),
      rssi: i('rssi', 0),
      minHr: i('min_hr', 50),
      maxHr: i('max_hr', 120),
      minSpo2: i('min_spo2', 92),
      name: (j['name'] ?? '').toString(),
    );
  }
}

class DeviceClient {
  final String host;
  final String password;

  const DeviceClient({required this.host, required this.password});

  Uri _uri(String path, {int port = 80}) => Uri(
        scheme: 'http',
        host: host,
        port: port,
        path: path,
        queryParameters: <String, String>{'key': password},
      );

  Uri streamUri() => _uri('/stream', port: kStreamPort);

  Future<http.Response> _get(String path,
      {Duration timeout = const Duration(seconds: 6)}) {
    return http.get(_uri(path)).timeout(timeout);
  }

  Future<StatusData> fetchStatus() async {
    final r = await _get('/status');
    if (r.statusCode != 200) throw ApiException(r.statusCode);
    final map = jsonDecode(utf8.decode(r.bodyBytes)) as Map<String, dynamic>;
    return StatusData.fromJson(map);
  }

  Future<Uint8List> fetchSnapshot() async {
    final r = await _get('/snapshot', timeout: const Duration(seconds: 20));
    if (r.statusCode != 200) throw ApiException(r.statusCode);
    return r.bodyBytes;
  }

  Future<void> sendSos() async {
    final r = await _get('/sos', timeout: const Duration(seconds: 8));
    if (r.statusCode != 200) throw ApiException(r.statusCode);
  }
}

// ===================== Video: read the MJPEG stream and save it as an AVI file =====================

// Cuts the incoming bytes of the camera stream into separate JPEG frames
// by reading the "Content-Length" line the board sends before every frame.
class MjpegParser {
  static final List<int> _lengthKey = 'Content-Length:'.codeUnits;
  static final List<int> _crlf = <int>[13, 10];
  static final List<int> _crlf2 = <int>[13, 10, 13, 10];

  final List<int> _buf = <int>[];

  static int _find(List<int> hay, List<int> needle, int from) {
    final n = needle.length;
    for (var i = from; i <= hay.length - n; i++) {
      var j = 0;
      while (j < n && hay[i + j] == needle[j]) {
        j++;
      }
      if (j == n) return i;
    }
    return -1;
  }

  List<Uint8List> add(List<int> data) {
    _buf.addAll(data);
    final out = <Uint8List>[];
    while (true) {
      final k = _find(_buf, _lengthKey, 0);
      if (k < 0) {
        if (_buf.length > 4096) {
          _buf.removeRange(0, _buf.length - 64);
        }
        break;
      }
      final lineEnd = _find(_buf, _crlf, k);
      if (lineEnd < 0) break;
      final lenText = String.fromCharCodes(
        _buf.sublist(k + _lengthKey.length, lineEnd),
      ).trim();
      final len = int.tryParse(lenText);
      if (len == null || len <= 0 || len > 3000000) {
        _buf.removeRange(0, lineEnd + 2);
        continue;
      }
      final headerEnd = _find(_buf, _crlf2, lineEnd);
      if (headerEnd < 0) break;
      final start = headerEnd + 4;
      if (_buf.length < start + len) break;
      out.add(Uint8List.fromList(_buf.sublist(start, start + len)));
      _buf.removeRange(0, start + len);
    }
    return out;
  }
}

class RecordedClip {
  final List<Uint8List> frames;
  final Duration duration; // time between the first and the last frame

  const RecordedClip(this.frames, this.duration);
}

// Records frames until: 60 seconds passed, the user pressed stop, the stream stalled
// for 10 seconds, the stream ended, or the clip got too big.
Future<RecordedClip> recordClip(
  Uri url, {
  required Duration maxDuration,
  required ValueNotifier<bool> stop,
  void Function(int frames, Duration elapsed)? onProgress,
}) async {
  final client = http.Client();
  final frames = <Uint8List>[];
  final parser = MjpegParser();
  final started = DateTime.now();
  DateTime? firstFrameAt;
  var lastFrameAt = DateTime.now();
  var totalBytes = 0;
  final done = Completer<void>();
  StreamSubscription<List<int>>? sub;
  Timer? ticker;

  void finish() {
    if (!done.isCompleted) done.complete();
  }

  try {
    final request = http.Request('GET', url);
    final response =
        await client.send(request).timeout(const Duration(seconds: 10));
    if (response.statusCode != 200) {
      throw ApiException(response.statusCode);
    }
    sub = response.stream.listen(
      (chunk) {
        for (final f in parser.add(chunk)) {
          frames.add(f);
          totalBytes += f.length;
          firstFrameAt ??= DateTime.now();
          lastFrameAt = DateTime.now();
        }
        if (totalBytes > kMaxClipBytes) finish();
      },
      onError: (Object _) => finish(),
      onDone: finish,
      cancelOnError: true,
    );
    ticker = Timer.periodic(const Duration(milliseconds: 500), (_) {
      final elapsed = DateTime.now().difference(started);
      onProgress?.call(frames.length, elapsed);
      final stalled =
          DateTime.now().difference(lastFrameAt) > const Duration(seconds: 10);
      if (elapsed >= maxDuration || stop.value || stalled) finish();
    });
    await done.future;
  } finally {
    ticker?.cancel();
    await sub?.cancel();
    client.close();
  }

  final first = firstFrameAt;
  final duration =
      first == null ? Duration.zero : lastFrameAt.difference(first);
  return RecordedClip(frames, duration);
}

// Reads the picture size from a JPEG file (looks for the "start of frame" marker).
(int, int) jpegSize(Uint8List b) {
  var i = 2;
  while (i + 9 < b.length) {
    if (b[i] != 0xFF) {
      i++;
      continue;
    }
    final m = b[i + 1];
    if (m == 0xFF) {
      i++;
      continue;
    }
    if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) {
      final h = (b[i + 5] << 8) | b[i + 6];
      final w = (b[i + 7] << 8) | b[i + 8];
      return (w, h);
    }
    if (m == 0xD8 || m == 0x01 || (m >= 0xD0 && m <= 0xD7)) {
      i += 2;
      continue;
    }
    final len = (b[i + 2] << 8) | b[i + 3];
    i += 2 + len;
  }
  return (640, 480);
}

// Builds a Motion-JPEG AVI file: every camera frame is stored as it is (no re-encoding).
Uint8List buildMjpegAvi(
  List<Uint8List> frames,
  int width,
  int height,
  double fps,
) {
  final n = frames.length;
  var maxFrame = 0;
  var moviData = 0;
  for (final f in frames) {
    if (f.length > maxFrame) maxFrame = f.length;
    moviData += 8 + f.length + (f.length.isOdd ? 1 : 0);
  }
  const hdrlTotal = 200;
  final moviListSize = 4 + moviData;
  final moviTotal = 8 + moviListSize;
  final idxTotal = 8 + 16 * n;
  final riffSize = 4 + hdrlTotal + moviTotal + idxTotal;
  final total = 8 + riffSize;

  final out = Uint8List(total);
  final bd = ByteData.view(out.buffer);
  var p = 0;

  void fourcc(String s) {
    for (var i = 0; i < 4; i++) {
      out[p++] = s.codeUnitAt(i);
    }
  }

  void u32(int v) {
    bd.setUint32(p, v, Endian.little);
    p += 4;
  }

  void u16(int v) {
    bd.setUint16(p, v, Endian.little);
    p += 2;
  }

  fourcc('RIFF');
  u32(riffSize);
  fourcc('AVI ');

  fourcc('LIST');
  u32(192);
  fourcc('hdrl');

  fourcc('avih');
  u32(56);
  u32((1000000 / fps).round()); // microseconds per frame
  u32((maxFrame * fps).round()); // max bytes per second
  u32(0); // padding granularity
  u32(0x10); // flags: has index
  u32(n); // total frames
  u32(0); // initial frames
  u32(1); // streams
  u32(maxFrame); // suggested buffer size
  u32(width);
  u32(height);
  u32(0);
  u32(0);
  u32(0);
  u32(0);

  fourcc('LIST');
  u32(116);
  fourcc('strl');

  fourcc('strh');
  u32(56);
  fourcc('vids');
  fourcc('MJPG');
  u32(0); // flags
  u16(0); // priority
  u16(0); // language
  u32(0); // initial frames
  u32(1000); // scale
  u32((fps * 1000).round()); // rate
  u32(0); // start
  u32(n); // length
  u32(maxFrame); // suggested buffer size
  u32(0xFFFFFFFF); // quality
  u32(0); // sample size
  u16(0);
  u16(0);
  u16(width);
  u16(height);

  fourcc('strf');
  u32(40);
  u32(40); // header size
  u32(width);
  u32(height);
  u16(1); // planes
  u16(24); // bit count
  fourcc('MJPG');
  u32(maxFrame); // image size
  u32(0);
  u32(0);
  u32(0);
  u32(0);

  fourcc('LIST');
  u32(moviListSize);
  fourcc('movi');
  final moviStart = p - 4;
  final offsets = <int>[];
  for (final f in frames) {
    offsets.add(p - moviStart);
    fourcc('00dc');
    u32(f.length);
    out.setRange(p, p + f.length, f);
    p += f.length;
    if (f.length.isOdd) {
      out[p++] = 0;
    }
  }

  fourcc('idx1');
  u32(16 * n);
  for (var i = 0; i < n; i++) {
    fourcc('00dc');
    u32(0x10);
    u32(offsets[i]);
    u32(frames[i].length);
  }
  return out;
}

Future<String> saveClipAsAvi(RecordedClip clip, String deviceName) async {
  final size = jpegSize(clip.frames.first);
  final seconds = clip.duration.inMilliseconds / 1000.0;
  var fps = seconds > 0 ? (clip.frames.length - 1) / seconds : 5.0;
  if (fps < 1) fps = 1;
  if (fps > 30) fps = 30;
  final avi = buildMjpegAvi(clip.frames, size.$1, size.$2, fps);

  final base = await getApplicationDocumentsDirectory();
  final folder = Directory('${base.path}/sos_videos');
  if (!await folder.exists()) {
    await folder.create(recursive: true);
  }
  final safe = deviceName.replaceAll(RegExp(r'[^A-Za-z0-9]'), '_');
  final stamp =
      DateTime.now().toIso8601String().replaceAll(':', '-').split('.').first;
  final file = File('${folder.path}/sos_${safe}_$stamp.avi');
  await file.writeAsBytes(avi, flush: true);
  return file.path;
}

String fmtDuration(Duration d) {
  final m = d.inMinutes.remainder(60).toString().padLeft(2, '0');
  final s = d.inSeconds.remainder(60).toString().padLeft(2, '0');
  return '$m:$s';
}

// ===================== Devices screen =====================
class DevicesPage extends StatefulWidget {
  const DevicesPage({super.key});

  @override
  State<DevicesPage> createState() => _DevicesPageState();
}

class _DevicesPageState extends State<DevicesPage> {
  List<DeviceInfo> _devices = <DeviceInfo>[];
  bool _loading = true;

  @override
  void initState() {
    super.initState();
    _load();
  }

  Future<void> _load() async {
    final d = await DeviceStore.load();
    if (!mounted) return;
    setState(() {
      _devices = d;
      _loading = false;
    });
  }

  Future<void> _addOrEdit([DeviceInfo? existing]) async {
    final result = await showDialog<DeviceInfo>(
      context: context,
      builder: (_) => DeviceEditDialog(existing: existing),
    );
    if (result == null) return;
    final list = List<DeviceInfo>.from(_devices);
    final i = list.indexWhere((d) => d.id == result.id);
    if (i >= 0) {
      list[i] = result;
    } else {
      list.add(result);
    }
    await DeviceStore.save(list);
    if (!mounted) return;
    setState(() => _devices = list);
  }

  Future<void> _delete(DeviceInfo d) async {
    final ok = await showDialog<bool>(
      context: context,
      builder: (ctx) => AlertDialog(
        title: const Text('حذف الجهاز'),
        content: Text('هل تريد حذف "${d.name}" من التطبيق؟ (الجهاز نفسه لا يتأثر)'),
        actions: [
          TextButton(
            onPressed: () => Navigator.pop(ctx, false),
            child: const Text('إلغاء'),
          ),
          FilledButton(
            onPressed: () => Navigator.pop(ctx, true),
            child: const Text('حذف'),
          ),
        ],
      ),
    );
    if (ok != true) return;
    final list = _devices.where((x) => x.id != d.id).toList();
    await DeviceStore.save(list);
    if (!mounted) return;
    setState(() => _devices = list);
  }

  Future<void> _open(DeviceInfo d) async {
    final password = await showDialog<String>(
      context: context,
      builder: (_) => PasswordDialog(deviceName: d.name),
    );
    if (password == null || password.isEmpty) return;
    if (!mounted) return;

    showDialog<void>(
      context: context,
      barrierDismissible: false,
      builder: (_) => const AlertDialog(
        content: Row(
          mainAxisSize: MainAxisSize.min,
          children: [
            CircularProgressIndicator(),
            SizedBox(width: 16),
            Text('جارٍ التحقق من كلمة السر...'),
          ],
        ),
      ),
    );

    final client = DeviceClient(host: d.host, password: password);
    StatusData? first;
    String? error;
    try {
      first = await client.fetchStatus();
    } on ApiException catch (e) {
      error = e.userMessage;
    } catch (_) {
      error = 'تعذر الاتصال بالجهاز. تأكد من العنوان ومن أن الهاتف على نفس الشبكة.';
    }

    if (!mounted) return;
    Navigator.of(context).pop(); // close the checking dialog

    if (first == null) {
      ScaffoldMessenger.of(context)
          .showSnackBar(SnackBar(content: Text(error ?? 'تعذر الاتصال.')));
      return;
    }
    await Navigator.of(context).push(
      MaterialPageRoute<void>(
        builder: (_) => DevicePage(device: d, client: client, initial: first!),
      ),
    );
  }

  @override
  Widget build(BuildContext context) {
    return Scaffold(
      appBar: AppBar(title: const Text('أجهزة المراقبة')),
      floatingActionButton: FloatingActionButton.extended(
        onPressed: () => _addOrEdit(),
        icon: const Icon(Icons.add),
        label: const Text('إضافة جهاز'),
      ),
      body: SafeArea(
        child: _loading
            ? const Center(child: CircularProgressIndicator())
            : _devices.isEmpty
                ? const Center(
                    child: Padding(
                      padding: EdgeInsets.all(24),
                      child: Text(
                        'لا توجد أجهزة بعد.\nاضغط "إضافة جهاز" وأدخل اسمه وعنوانه.\n'
                        'لكل جهاز كلمة سر خاصة به، ولا يحفظها التطبيق.',
                        textAlign: TextAlign.center,
                        style: TextStyle(color: kTextDim, fontSize: 16, height: 1.6),
                      ),
                    ),
                  )
                : ListView.separated(
                    padding: const EdgeInsets.fromLTRB(16, 8, 16, 96),
                    itemCount: _devices.length,
                    separatorBuilder: (_, __) => const SizedBox(height: 10),
                    itemBuilder: (_, i) {
                      final d = _devices[i];
                      return Material(
                        color: kSurface,
                        borderRadius: BorderRadius.circular(14),
                        child: InkWell(
                          borderRadius: BorderRadius.circular(14),
                          onTap: () => _open(d),
                          child: Padding(
                            padding: const EdgeInsets.symmetric(
                                horizontal: 16, vertical: 14),
                            child: Row(
                              children: [
                                const Icon(Icons.lock_outline, color: kTextDim),
                                const SizedBox(width: 14),
                                Expanded(
                                  child: Column(
                                    crossAxisAlignment: CrossAxisAlignment.start,
                                    children: [
                                      Text(
                                        d.name,
                                        style: const TextStyle(
                                          color: kText,
                                          fontSize: 18,
                                          fontWeight: FontWeight.w600,
                                        ),
                                      ),
                                      const SizedBox(height: 4),
                                      Text(
                                        d.host,
                                        textDirection: TextDirection.ltr,
                                        style: const TextStyle(
                                            color: kTextDim, fontSize: 14),
                                      ),
                                    ],
                                  ),
                                ),
                                PopupMenuButton<String>(
                                  onSelected: (v) {
                                    if (v == 'edit') _addOrEdit(d);
                                    if (v == 'delete') _delete(d);
                                  },
                                  itemBuilder: (_) => const [
                                    PopupMenuItem(
                                        value: 'edit', child: Text('تعديل')),
                                    PopupMenuItem(
                                        value: 'delete', child: Text('حذف')),
                                  ],
                                ),
                              ],
                            ),
                          ),
                        ),
                      );
                    },
                  ),
      ),
    );
  }
}

class DeviceEditDialog extends StatefulWidget {
  final DeviceInfo? existing;

  const DeviceEditDialog({super.key, this.existing});

  @override
  State<DeviceEditDialog> createState() => _DeviceEditDialogState();
}

class _DeviceEditDialogState extends State<DeviceEditDialog> {
  late final TextEditingController _name;
  late final TextEditingController _host;
  String? _error;

  @override
  void initState() {
    super.initState();
    _name = TextEditingController(text: widget.existing?.name ?? '');
    _host = TextEditingController(text: widget.existing?.host ?? '');
  }

  @override
  void dispose() {
    _name.dispose();
    _host.dispose();
    super.dispose();
  }

  void _save() {
    final name = _name.text.trim();
    var host = _host.text.trim();
    host = host.replaceAll(RegExp(r'^https?://'), '');
    host = host.split('/').first;
    host = host.split(':').first;
    if (name.isEmpty || name.length > 30) {
      setState(() => _error = 'اكتب اسمًا للجهاز (حتى 30 حرفًا).');
      return;
    }
    if (!RegExp(r'^[A-Za-z0-9.\-]+$').hasMatch(host)) {
      setState(() => _error = 'العنوان غير صحيح. مثال: 192.168.1.50');
      return;
    }
    Navigator.pop(
      context,
      DeviceInfo(
        id: widget.existing?.id ??
            DateTime.now().microsecondsSinceEpoch.toString(),
        name: name,
        host: host,
      ),
    );
  }

  @override
  Widget build(BuildContext context) {
    return AlertDialog(
      title: Text(widget.existing == null ? 'إضافة جهاز' : 'تعديل الجهاز'),
      content: SingleChildScrollView(
        child: Column(
          mainAxisSize: MainAxisSize.min,
          children: [
            TextField(
              controller: _name,
              decoration: const InputDecoration(
                labelText: 'اسم الجهاز (مثال: غرفة المريض)',
              ),
            ),
            const SizedBox(height: 12),
            TextField(
              controller: _host,
              keyboardType: TextInputType.url,
              textDirection: TextDirection.ltr,
              decoration: const InputDecoration(
                labelText: 'عنوان اللوحة (مثال: 192.168.1.50)',
              ),
            ),
            if (_error != null) ...[
              const SizedBox(height: 10),
              Text(_error!, style: const TextStyle(color: kAlertBorder)),
            ],
          ],
        ),
      ),
      actions: [
        TextButton(
          onPressed: () => Navigator.pop(context),
          child: const Text('إلغاء'),
        ),
        FilledButton(onPressed: _save, child: const Text('حفظ')),
      ],
    );
  }
}

class PasswordDialog extends StatefulWidget {
  final String deviceName;

  const PasswordDialog({super.key, required this.deviceName});

  @override
  State<PasswordDialog> createState() => _PasswordDialogState();
}

class _PasswordDialogState extends State<PasswordDialog> {
  final TextEditingController _c = TextEditingController();
  bool _hide = true;
  String? _error;

  @override
  void dispose() {
    _c.dispose();
    super.dispose();
  }

  void _submit() {
    final v = _c.text.trim();
    if (!RegExp(r'^[A-Za-z0-9_\-]{1,64}$').hasMatch(v)) {
      setState(() => _error = 'حروف إنجليزية وأرقام و - _ فقط.');
      return;
    }
    Navigator.pop(context, v);
  }

  @override
  Widget build(BuildContext context) {
    return AlertDialog(
      title: Text('كلمة سر: ${widget.deviceName}'),
      content: TextField(
        controller: _c,
        autofocus: true,
        obscureText: _hide,
        textDirection: TextDirection.ltr,
        onSubmitted: (_) => _submit(),
        decoration: InputDecoration(
          labelText: 'كلمة السر',
          errorText: _error,
          suffixIcon: IconButton(
            icon: Icon(_hide ? Icons.visibility : Icons.visibility_off),
            onPressed: () => setState(() => _hide = !_hide),
          ),
        ),
      ),
      actions: [
        TextButton(
          onPressed: () => Navigator.pop(context),
          child: const Text('إلغاء'),
        ),
        FilledButton(onPressed: _submit, child: const Text('دخول')),
      ],
    );
  }
}

// ===================== Device page =====================
class _Reading {
  final String value;
  final String note;
  final bool alert;

  const _Reading(this.value, this.note, this.alert);
}

class VitalCard extends StatelessWidget {
  final String title;
  final String unit;
  final _Reading reading;
  final Color bg;
  final Color labelColor;

  const VitalCard({
    super.key,
    required this.title,
    required this.unit,
    required this.reading,
    required this.bg,
    required this.labelColor,
  });

  @override
  Widget build(BuildContext context) {
    return Container(
      padding: const EdgeInsets.symmetric(horizontal: 20, vertical: 18),
      decoration: BoxDecoration(
        color: bg,
        borderRadius: BorderRadius.circular(16),
        border: Border.all(
          color: reading.alert ? kAlertBorder : bg,
          width: 3,
        ),
      ),
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.start,
        children: [
          Text(
            title,
            style: TextStyle(
              color: labelColor,
              fontSize: 18,
              fontWeight: FontWeight.w600,
            ),
          ),
          const SizedBox(height: 6),
          Row(
            crossAxisAlignment: CrossAxisAlignment.baseline,
            textBaseline: TextBaseline.alphabetic,
            children: [
              Text(
                reading.value,
                style: const TextStyle(
                  color: Colors.white,
                  fontSize: 72,
                  fontWeight: FontWeight.bold,
                  height: 1.1,
                ),
              ),
              const SizedBox(width: 10),
              Text(unit, style: TextStyle(color: labelColor, fontSize: 18)),
            ],
          ),
          const SizedBox(height: 6),
          Text(reading.note, style: TextStyle(color: labelColor, fontSize: 16)),
        ],
      ),
    );
  }
}

class DevicePage extends StatefulWidget {
  final DeviceInfo device;
  final DeviceClient client;
  final StatusData initial;

  const DevicePage({
    super.key,
    required this.device,
    required this.client,
    required this.initial,
  });

  @override
  State<DevicePage> createState() => _DevicePageState();
}

class _DevicePageState extends State<DevicePage> {
  late StatusData _status;
  DateTime? _lastOk;
  int _fails = 0;
  bool _inFlight = false;
  String? _banner;
  Timer? _timer;

  @override
  void initState() {
    super.initState();
    _status = widget.initial;
    _lastOk = DateTime.now();
    WakelockPlus.enable();
    _timer = Timer.periodic(kPollEvery, (_) => _poll());
  }

  @override
  void dispose() {
    _timer?.cancel();
    WakelockPlus.disable();
    super.dispose();
  }

  Future<void> _poll() async {
    if (_inFlight) return;
    _inFlight = true;
    try {
      final s = await widget.client.fetchStatus();
      if (!mounted) return;
      setState(() {
        _status = s;
        _lastOk = DateTime.now();
        _fails = 0;
        _banner = null;
      });
    } on ApiException catch (e) {
      if (!mounted) return;
      if (e.code == 401 || e.code == 429) {
        _timer?.cancel();
        final messenger = ScaffoldMessenger.of(context);
        Navigator.of(context).pop();
        messenger.showSnackBar(SnackBar(content: Text(e.userMessage)));
        return;
      }
      setState(() {
        _fails++;
        _banner = e.userMessage;
      });
    } catch (_) {
      if (!mounted) return;
      setState(() {
        _fails++;
        _banner = 'لا يوجد اتصال بالجهاز';
      });
    } finally {
      _inFlight = false;
    }
  }

  bool get _connected => _fails < 2;

  _Reading _hrReading() {
    final s = _status;
    if (!_connected) return const _Reading('--', 'لا يوجد اتصال', false);
    if (!s.demo && !s.sensorOk) {
      return const _Reading('--', 'المستشعر غير متصل', false);
    }
    if (!s.finger) {
      return const _Reading('--', 'لا يوجد إصبع على المستشعر', false);
    }
    if (!s.hrValid) return const _Reading('…', 'جارٍ تحليل الإشارة', false);
    final bad = s.hr > s.maxHr || s.hr < s.minHr;
    return _Reading(
      '${s.hr}',
      bad ? 'خارج الحدود (${s.minHr} إلى ${s.maxHr})' : 'ضمن الحدود',
      bad,
    );
  }

  _Reading _spo2Reading() {
    final s = _status;
    if (!_connected) return const _Reading('--', 'لا يوجد اتصال', false);
    if (!s.demo && !s.sensorOk) {
      return const _Reading('--', 'المستشعر غير متصل', false);
    }
    if (!s.finger) {
      return const _Reading('--', 'لا يوجد إصبع على المستشعر', false);
    }
    if (!s.spo2Valid) return const _Reading('…', 'جارٍ تحليل الإشارة', false);
    final bad = s.spo2 < s.minSpo2;
    return _Reading(
      '${s.spo2}',
      bad ? 'أقل من الحد (${s.minSpo2}%)' : 'ضمن الحدود',
      bad,
    );
  }

  Future<void> _photo() async {
    showDialog<void>(
      context: context,
      barrierDismissible: false,
      builder: (_) => const AlertDialog(
        content: Row(
          mainAxisSize: MainAxisSize.min,
          children: [
            CircularProgressIndicator(),
            SizedBox(width: 16),
            Text('جارٍ التقاط الصورة...'),
          ],
        ),
      ),
    );
    Uint8List? bytes;
    String? error;
    try {
      bytes = await widget.client.fetchSnapshot();
    } on ApiException catch (e) {
      error = e.userMessage;
    } catch (_) {
      error = 'تعذر التقاط الصورة. تحقق من الاتصال.';
    }
    if (!mounted) return;
    Navigator.of(context).pop(); // close the waiting dialog
    if (bytes == null) {
      ScaffoldMessenger.of(context)
          .showSnackBar(SnackBar(content: Text(error ?? 'تعذر التقاط الصورة.')));
      return;
    }
    await showDialog<void>(
      context: context,
      builder: (_) => PhotoDialog(bytes: bytes!),
    );
  }

  Future<void> _sos() async {
    final ok = await showDialog<bool>(
      context: context,
      builder: (ctx) => AlertDialog(
        title: const Text('إرسال استغاثة؟'),
        content: const Text(
          'سيُرسَل طلب الاستغاثة إلى الجهاز (تليجرام والجرس) '
          'ويبدأ تسجيل فيديو لمدة دقيقة كحد أقصى.',
        ),
        actions: [
          TextButton(
            onPressed: () => Navigator.pop(ctx, false),
            child: const Text('إلغاء'),
          ),
          FilledButton(
            style: FilledButton.styleFrom(
              backgroundColor: kSos,
              foregroundColor: Colors.white,
            ),
            onPressed: () => Navigator.pop(ctx, true),
            child: const Text('استغاثة'),
          ),
        ],
      ),
    );
    if (ok != true || !mounted) return;
    await showDialog<void>(
      context: context,
      barrierDismissible: false,
      builder: (_) => SosDialog(device: widget.device, client: widget.client),
    );
  }

  @override
  Widget build(BuildContext context) {
    final hr = _hrReading();
    final ox = _spo2Reading();
    final age =
        _lastOk == null ? null : DateTime.now().difference(_lastOk!).inSeconds;

    return Scaffold(
      appBar: AppBar(title: Text(widget.device.name)),
      body: SafeArea(
        child: SingleChildScrollView(
          padding: const EdgeInsets.all(16),
          child: Column(
            crossAxisAlignment: CrossAxisAlignment.stretch,
            children: [
              Text(
                _connected ? 'متصل' : (_banner ?? 'لا يوجد اتصال بالجهاز'),
                style: TextStyle(
                  color: _connected ? kTextDim : kAlertBorder,
                  fontSize: 15,
                ),
              ),
              if (_status.demo) ...[
                const SizedBox(height: 10),
                Container(
                  padding: const EdgeInsets.all(12),
                  decoration: BoxDecoration(
                    border: Border.all(color: kWarn, width: 1.5),
                    borderRadius: BorderRadius.circular(10),
                  ),
                  child: const Text(
                    'وضع تجريبي: القيم أدناه غير حقيقية.',
                    style: TextStyle(color: kWarn, fontSize: 15),
                  ),
                ),
              ],
              const SizedBox(height: 14),
              VitalCard(
                title: 'النبض',
                unit: 'نبضة/دقيقة',
                reading: hr,
                bg: kHrCard,
                labelColor: kHrLabel,
              ),
              const SizedBox(height: 16),
              VitalCard(
                title: 'الأكسجين في الدم (SpO2)',
                unit: '%',
                reading: ox,
                bg: kSpo2Card,
                labelColor: kSpo2Label,
              ),
              const SizedBox(height: 12),
              Text(
                age == null ? 'لم يتم التحديث بعد' : 'آخر تحديث: قبل $age ثانية',
                style: const TextStyle(color: kTextDim, fontSize: 14),
              ),
              const SizedBox(height: 22),
              OutlinedButton.icon(
                onPressed: _connected ? _photo : null,
                icon: const Icon(Icons.photo_camera),
                label: const Padding(
                  padding: EdgeInsets.symmetric(vertical: 12),
                  child: Text('التقاط صورة', style: TextStyle(fontSize: 17)),
                ),
              ),
              const SizedBox(height: 16),
              SizedBox(
                height: 68,
                child: FilledButton.icon(
                  style: FilledButton.styleFrom(
                    backgroundColor: kSos,
                    foregroundColor: Colors.white,
                  ),
                  onPressed: _sos,
                  icon: const Icon(Icons.warning_amber_rounded, size: 28),
                  label: const Text(
                    'استغاثة',
                    style: TextStyle(fontSize: 22, fontWeight: FontWeight.bold),
                  ),
                ),
              ),
              const SizedBox(height: 8),
              const Text(
                'زر الاستغاثة يرسل التنبيه للجهاز ويسجّل فيديو (حتى 60 ثانية) على هذا الهاتف.',
                style: TextStyle(color: kTextDim, fontSize: 13),
              ),
            ],
          ),
        ),
      ),
    );
  }
}

class PhotoDialog extends StatelessWidget {
  final Uint8List bytes;

  const PhotoDialog({super.key, required this.bytes});

  Future<void> _share() async {
    final dir = await getTemporaryDirectory();
    final file = File(
        '${dir.path}/snapshot_${DateTime.now().millisecondsSinceEpoch}.jpg');
    await file.writeAsBytes(bytes, flush: true);
    await Share.shareXFiles([XFile(file.path, mimeType: 'image/jpeg')]);
  }

  @override
  Widget build(BuildContext context) {
    return AlertDialog(
      contentPadding: const EdgeInsets.all(12),
      content: SingleChildScrollView(
        child: ClipRRect(
          borderRadius: BorderRadius.circular(8),
          child: Image.memory(bytes, fit: BoxFit.contain, gaplessPlayback: true),
        ),
      ),
      actions: [
        TextButton(onPressed: _share, child: const Text('مشاركة')),
        FilledButton(
          onPressed: () => Navigator.pop(context),
          child: const Text('إغلاق'),
        ),
      ],
    );
  }
}

// ===================== SOS: notify the device, then record up to 60 seconds =====================
class SosDialog extends StatefulWidget {
  final DeviceInfo device;
  final DeviceClient client;

  const SosDialog({super.key, required this.device, required this.client});

  @override
  State<SosDialog> createState() => _SosDialogState();
}

class _SosDialogState extends State<SosDialog> {
  String _phase = 'sending'; // sending, recording, saving, done, failed
  String _sosResult = '';
  String _failMessage = '';
  int _frames = 0;
  Duration _elapsed = Duration.zero;
  String? _filePath;
  int _fileBytes = 0;
  final ValueNotifier<bool> _stop = ValueNotifier<bool>(false);

  @override
  void initState() {
    super.initState();
    _run();
  }

  @override
  void dispose() {
    _stop.value = true;
    _stop.dispose();
    super.dispose();
  }

  Future<void> _run() async {
    // 1) Tell the device: Telegram alert + buzzer (same as the physical button).
    try {
      await widget.client.sendSos();
      _sosResult =
          'وصل طلب الاستغاثة إلى الجهاز، وسيرسله إلى تليجرام ويشغّل الجرس.';
    } on ApiException catch (e) {
      _sosResult = 'تعذر إرسال الاستغاثة إلى الجهاز: ${e.userMessage}';
    } catch (_) {
      _sosResult = 'تعذر إرسال الاستغاثة إلى الجهاز: لا يوجد اتصال.';
    }
    if (!mounted) return;
    setState(() => _phase = 'recording');

    // 2) Record the camera stream (60 seconds at most).
    RecordedClip? clip;
    try {
      clip = await recordClip(
        widget.client.streamUri(),
        maxDuration: kRecordMax,
        stop: _stop,
        onProgress: (frames, elapsed) {
          if (!mounted) return;
          setState(() {
            _frames = frames;
            _elapsed = elapsed;
          });
        },
      );
    } on ApiException catch (e) {
      _fail('تعذر بدء التسجيل: ${e.userMessage}');
      return;
    } catch (_) {
      _fail('تعذر بدء التسجيل. تحقق من الاتصال بالكاميرا.');
      return;
    }
    if (!mounted) return;
    if (clip == null || clip.frames.length < 2) {
      _fail('لم يصل فيديو كافٍ من الكاميرا.');
      return;
    }

    // 3) Save as an AVI file on the phone.
    setState(() => _phase = 'saving');
    try {
      final path = await saveClipAsAvi(clip, widget.device.name);
      final size = await File(path).length();
      if (!mounted) return;
      setState(() {
        _filePath = path;
        _fileBytes = size;
        _phase = 'done';
      });
    } catch (_) {
      _fail('تعذر حفظ الفيديو على الهاتف.');
    }
  }

  void _fail(String message) {
    if (!mounted) return;
    setState(() {
      _failMessage = message;
      _phase = 'failed';
    });
  }

  Future<void> _share() async {
    final path = _filePath;
    if (path == null) return;
    await Share.shareXFiles(
      [XFile(path, mimeType: 'video/x-msvideo')],
      text: 'تسجيل استغاثة - ${widget.device.name}',
    );
  }

  String _title() {
    switch (_phase) {
      case 'sending':
        return 'جارٍ إرسال الاستغاثة';
      case 'recording':
        return 'جارٍ تسجيل الفيديو';
      case 'saving':
        return 'جارٍ حفظ الفيديو';
      case 'done':
        return 'تم حفظ الفيديو';
      default:
        return 'تعذر إكمال التسجيل';
    }
  }

  List<Widget> _content() {
    final widgets = <Widget>[];
    if (_sosResult.isNotEmpty) {
      widgets.add(Text(_sosResult, style: const TextStyle(height: 1.5)));
      widgets.add(const SizedBox(height: 14));
    }
    if (_phase == 'recording') {
      final secs = _elapsed.inMilliseconds / 1000.0;
      final fps = secs > 1 ? (_frames / secs).toStringAsFixed(1) : '--';
      widgets.add(Text(
        '${fmtDuration(_elapsed)} / ${fmtDuration(kRecordMax)}',
        style: const TextStyle(fontSize: 30, fontWeight: FontWeight.bold),
      ));
      widgets.add(const SizedBox(height: 6));
      widgets.add(Text('الإطارات: $_frames   (نحو $fps إطار/ثانية)',
          style: const TextStyle(color: kTextDim)));
      widgets.add(const SizedBox(height: 6));
      widgets.add(const Text(
        'يتوقف التسجيل عند دقيقة، أو عند الضغط على إيقاف، أو إذا انقطع البث.',
        style: TextStyle(color: kTextDim, fontSize: 13),
      ));
    } else if (_phase == 'done') {
      final mb = (_fileBytes / (1024 * 1024)).toStringAsFixed(1);
      widgets.add(Text('المدة: ${fmtDuration(_elapsed)}   الإطارات: $_frames   الحجم: $mb MB'));
      widgets.add(const SizedBox(height: 8));
      widgets.add(const Text(
        'الملف بصيغة AVI (Motion-JPEG). شغّله بـ VLC أو MX Player أو على الكمبيوتر. '
        'استعمل "مشاركة" لإرساله إلى تليجرام أو غيره.',
        style: TextStyle(color: kTextDim, fontSize: 13, height: 1.5),
      ));
    } else if (_phase == 'failed') {
      widgets.add(Text(_failMessage));
    } else {
      widgets.add(const Text('يرجى الانتظار...'));
    }
    return widgets;
  }

  List<Widget> _actions() {
    switch (_phase) {
      case 'recording':
        return [
          FilledButton(
            onPressed: () => _stop.value = true,
            child: const Text('إيقاف التسجيل'),
          ),
        ];
      case 'done':
        return [
          TextButton(onPressed: _share, child: const Text('مشاركة الفيديو')),
          FilledButton(
            onPressed: () => Navigator.pop(context),
            child: const Text('إغلاق'),
          ),
        ];
      case 'failed':
        return [
          FilledButton(
            onPressed: () => Navigator.pop(context),
            child: const Text('إغلاق'),
          ),
        ];
      default:
        return const <Widget>[];
    }
  }

  @override
  Widget build(BuildContext context) {
    final canClose = _phase == 'done' || _phase == 'failed';
    return PopScope(
      canPop: canClose,
      child: AlertDialog(
        title: Text(_title()),
        content: SingleChildScrollView(
          child: Column(
            mainAxisSize: MainAxisSize.min,
            crossAxisAlignment: CrossAxisAlignment.start,
            children: _content(),
          ),
        ),
        actions: _actions(),
      ),
    );
  }
}
