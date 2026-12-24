// The channel page's command line and storage (a pre-js: it runs on the page's main thread
// and in the workers, which have no window).
//
// The console's storage is /nand, kept in the browser's IndexedDB so the Miis and the channel's
// save are still there next time. The channel's own files come with the page, under /base, and
// are copied in at every start so they are never stale.
if (typeof window !== "undefined") {
  Module["arguments"] = ["/disc/sys", "/nand"];

  // The channel's own HTTP requests (recomp/runtime/net_web.c): fetched here, from the page's thread, through
  // this site's proxy/<server>/ paths, beside the page (a browser can't reach the real servers itself), then handed back as the
  // bytes the server would have sent. Only the servers named here exist; any other name gets a 502.
  var servers = {"vt.wii.rc24.xyz": "proxy/vt", "vtp.wii.rc24.xyz": "proxy/vtp"};
  var encoder = new TextEncoder();
  var reply = function (status, text, headers, body, length) {
    var head = "HTTP/1.1 " + status + " " + text + "\r\n";
    Object.keys(headers).forEach(function (name) { head += name + ": " + headers[name] + "\r\n"; });
    var top = encoder.encode(head + "Content-Length: " + (length === undefined ? body.length : length) + "\r\nConnection: keep-alive\r\n\r\n");
    var all = new Uint8Array(top.length + body.length);
    all.set(top);
    all.set(body, top.length);
    return all;
  };
  var answer = async function (request) {
    var text = new TextDecoder("latin1").decode(request), end = text.indexOf("\r\n\r\n");
    var lines = text.slice(0, end < 0 ? text.length : end).split("\r\n"), first = lines[0].split(" "), headers = {};
    lines.slice(1).forEach(function (line) {
      var colon = line.indexOf(":");
      if (colon > 0) headers[line.slice(0, colon).trim().toLowerCase()] = line.slice(colon + 1).trim();
    });
    var host = (headers["host"] || "").split(":")[0].toLowerCase(), method = first[0], path = first[1] || "/";
    if (host === "conntest.nintendowifi.net") return reply(200, "OK", {"Content-Type": "text/plain", "X-Organization": "Nintendo"}, encoder.encode("ok"));
    if (!servers[host]) return reply(502, "Bad Gateway", {}, new Uint8Array(0));
    var options = {method: method, cache: "no-store"}, body = request.subarray(end + 4);
    if (method !== "GET" && method !== "HEAD" && body.length) {
      options.body = body;
      if (headers["content-type"]) options.headers = {"Content-Type": headers["content-type"]};
    }
    var response = await fetch(servers[host] + path, options), kept = {};
    // Named as the servers do (nginx), for a program that looks for them by their exact spelling.
    kept["Server"] = "nginx";
    kept["Date"] = new Date().toUTCString();  // A program that checks the clock against the server's reads this.
    kept["Accept-Ranges"] = "bytes";
    [["content-type", "Content-Type"], ["last-modified", "Last-Modified"], ["etag", "ETag"]].forEach(function (pair) { if (response.headers.get(pair[0])) kept[pair[1]] = response.headers.get(pair[0]); });
    // A HEAD answer carries the length of the file it stands for, but no bytes.
    if (method === "HEAD") return reply(response.status, response.statusText || "OK", kept, new Uint8Array(0), +response.headers.get("content-length") || 0);
    return reply(response.status, response.statusText || "OK", kept, new Uint8Array(await response.arrayBuffer()));
  };
  // The program hands over where its request lies (slot: a request's state and length words, then room for the
  // answer), and gets the answer written straight into memory both share, then its state set to done (2).
  // A closed socket's request has state 3 by then, and its slot is only freed (0).
  Module["wiiHttp"] = async function (slot, sentPointer, sentLength, answerPointer, answerBytes) {
    var sent = HEAPU8.slice(sentPointer, sentPointer + sentLength), response;
    try {
      response = await answer(sent);
    } catch (error) {
      console.error("net: " + error);
      response = reply(502, "Bad Gateway", {}, new Uint8Array(0));
    }
    if (response.length > answerBytes) response = reply(502, "Bad Gateway", {}, encoder.encode("The answer is too big for the console."));
    HEAPU8.set(response, answerPointer);
    var words = new Int32Array(HEAPU8.buffer), at = slot >> 2;
    Atomics.store(words, at + 1, response.length);
    if (Atomics.compareExchange(words, at, 1, 2) === 3) Atomics.store(words, at, 0);
  };
  Module["preRun"] = (Module["preRun"] || []).concat([function () {
    function copyTree(from, to) {
      FS.mkdirTree(to);
      FS.readdir(from).forEach(function (name) {
        if (name === "." || name === "..") return;
        var source = from + "/" + name, target = to + "/" + name;
        if (FS.isDir(FS.stat(source).mode)) copyTree(source, target);
        else if (!FS.analyzePath(target).exists || FS.stat(target).size !== FS.stat(source).size) FS.writeFile(target, FS.readFile(source));  // Kept as it is, so it isn't saved again.
      });
    }
    // ?log=2 in the address prints frame times and where the graphics thread waits, to the console.
    var log = new URLSearchParams(location.search).get("log");
    if (log) ENV.WII_RECOMP_FRAME_LOG = log;
    // ?trace=all prints every call the channel makes to the console's system software.
    var tracefrom = new URLSearchParams(location.search).get("tracefrom");
    if (tracefrom) ENV.WII_RECOMP_TRACE_FROM = tracefrom;  // ?tracefrom=0 logs the calls of functions built with WII_RECOMP_EMIT_TRACE.
    var trace = new URLSearchParams(location.search).get("trace");
    if (trace) ENV.WII_RECOMP_IOS_TRACE = trace;
    // The shaders the channel has drawn with are kept here, so the next start builds them all before the first picture.
    ENV.WII_RECOMP_TITLE_DATA = "/nand/title-data";
    // ?inline=1 runs the graphics commands on the game's own thread instead of a worker of their own (to compare, or if the worker misbehaves).
    if (new URLSearchParams(location.search).get("inline")) ENV.WII_RECOMP_GX_INLINE = "1";
    // Where the game's saves go (the Mii database, its settings): without this they land in memory and are gone on reload.
    ENV.WII_RECOMP_SAVES = "/nand/saves";
    // The picture is drawn at 3/2 of the Wii's size, which is 720 lines for its 480: no more than the page shows.
    ENV.WII_RECOMP_SCALE = new URLSearchParams(location.search).get("scale") || "3/2";
    var skip = new URLSearchParams(location.search).get("skip"), scale = new URLSearchParams(location.search).get("scale");
    if (skip) ENV.WII_WEB_SKIP = skip;
    if (scale) ENV.WII_RECOMP_SCALE = scale;
    FS.mkdir("/nand");
    FS.mount(IDBFS, {}, "/nand");
    addRunDependency("storage");
    FS.syncfs(true, function (error) {
      if (error) console.error("storage: " + error);
      // Every visitor is a console of their own, so the Wii Number WiiConnect24 services see is theirs, kept
      // between visits. The model is 7, which no real Wii (1), dev kit or debugger has, so it can't clash with one.
      var numberFile = "/nand/web/wii-number.txt";
      if (!FS.analyzePath(numberFile).exists) {
        var random = crypto.getRandomValues(new Uint32Array(2));
        FS.mkdirTree("/nand/web");
        FS.writeFile(numberFile, (random[0] >>> 0).toString(16) + "," + (random[1] % 32));
      }
      ENV.WII_RECOMP_WII_NUMBER = FS.readFile(numberFile, {encoding: "utf8"}) + ",7";
      // Miis are the Mii Channel's, kept in the browser's storage for the whole site (this page's /nand is the same one
      // the Mii Channel's page uses when both are served from one address), so a Mii made there is here. ?seedmii=1
      // gives a console with none a first Mii of its own (a build made with --mii has one), for trying a channel alone.
      if (Module["newMii"] && new URLSearchParams(location.search).get("seedmii")) ENV.WII_RECOMP_NEW_MII = Module["newMii"];
      var miis = "/nand/saves/shared2/menu/FaceLib/RFL_DB.dat";
      if (!(new URLSearchParams(location.search).get("seedmii")) && Module["needsMii"]) {
        var database = FS.analyzePath(miis).exists ? FS.readFile(miis) : new Uint8Array(0), found = false;
        for (var m = 0; m < 100 && !found; m++) for (var b = 0; b < 74 && !found; b++) found = database[4 + m * 74 + b] !== 0 && database[4 + m * 74 + b] !== undefined;
        var note = document.getElementById("note");
        if (!found && note) {
          note.innerHTML = 'This channel needs a Mii. <a href="' + Module["needsMii"] + '">Make one in the Mii Channel</a>, then come back.';
          note.hidden = false;
        }
      }
      copyTree("/base/title", "/nand/title");
      // A list of shaders recorded in advance goes in only if there is none yet: the browser's own has it and more.
      if (FS.analyzePath("/base/title-data").exists) FS.readdir("/base/title-data").forEach(function (id) {
        if (id === "." || id === ".." || FS.analyzePath("/nand/title-data/" + id + "/shaders.bin").exists) return;
        FS.mkdirTree("/nand/title-data/" + id);
        FS.writeFile("/nand/title-data/" + id + "/shaders.bin", FS.readFile("/base/title-data/" + id + "/shaders.bin"));
      });
      if (FS.analyzePath("/base/shared1").exists) copyTree("/base/shared1", "/nand/shared1");
      // The country this console is set to, found from where the visitor is. A channel that asks for one
      // (Everybody Votes) starts with it. ?country=CA picks one by hand.
      locate().then(function (where) {
        ENV.WII_RECOMP_LOCATION = where;
        removeRunDependency("storage");
      });
    });
    // The Wii's country numbers for the Americas (the rest have no Everybody Votes of this channel's region); 49 is the United States.
    var COUNTRIES = {AI: 8, AG: 9, AR: 10, AW: 11, BS: 12, BB: 13, BZ: 14, BO: 15, BR: 16, VG: 17, CA: 18, KY: 19, CL: 20, CO: 21,
      CR: 22, DM: 23, DO: 24, EC: 25, SV: 26, GF: 27, GD: 28, GP: 29, GT: 30, GY: 31, HT: 32, HN: 33, JM: 34, MQ: 35, MX: 36,
      MS: 37, NI: 39, PA: 40, PY: 41, PE: 42, KN: 43, LC: 44, VC: 45, SR: 46, TT: 47, TC: 48, US: 49, UY: 50, VI: 51, VE: 52};
    // Where the visitor is, as the Wii's region setting holds it: "country,region,latitude,longitude", the last two in
    // 360/65536 degrees. The server's /geo answer ({country, region, lat, lon}, from the visitor's address) is used when
    // there is one, else the browser's language. ?country=CA&region=Ontario picks one by hand. The region is the
    // nearest of the country's to the visitor's place, or the one named; its own place goes in, not the visitor's.
    function locate() {
      var query = new URLSearchParams(location.search);
      function place(guess) {
        var code = COUNTRIES[(guess.country || "").toUpperCase()] || 49, list = (typeof WII_REGIONS !== "undefined" && WII_REGIONS[code]) || [""], pick = 1;
        if (list.length > 2) {
          pick = 2;  // The country's first region, when nothing says better.
          var best = Infinity, lat = parseFloat(guess.lat), lon = parseFloat(guess.lon);
          for (var i = 2; i < list.length; i++) {
            if (guess.region && list[i][0].toLowerCase() === String(guess.region).toLowerCase()) { pick = i; best = -1; break; }
            if (isNaN(lat) || isNaN(lon)) continue;
            var dy = list[i][1] - lat, dx = (list[i][2] - lon) * Math.cos(lat * Math.PI / 180), d = dx * dx + dy * dy;
            if (d < best) { best = d; pick = i; }
          }
        }
        var entry = list[pick] || ["", 0, 0];
        function degrees(value) { return Math.round(value / 0.0054931640625) & 0xffff; }
        return [code, pick, degrees(entry[1]), degrees(entry[2])].join(",");
      }
      if (query.get("country")) return Promise.resolve(place({country: query.get("country"), region: query.get("region")}));
      var timeout = new Promise(function (resolve) { setTimeout(resolve, 2000, null); });
      var asked = fetch("geo", {cache: "no-store"}).then(function (r) { return r.ok ? r.json() : null; }).catch(function () { return null; });
      return Promise.race([asked, timeout]).then(function (answer) {
        var guess = answer || {};
        if (!guess.country || guess.country === "XX" || guess.country === "T1") guess = {country: (navigator.language || "").split("-")[1] || ""};
        return place(guess);
      });
    }
    var saving = false;
    function save() {
      if (saving) return;
      saving = true;
      FS.syncfs(false, function () { saving = false; });
    }
    setInterval(save, 5000);
    document.addEventListener("visibilitychange", function () { if (document.hidden) save(); });
    window.addEventListener("pagehide", save);
  }]);
}

