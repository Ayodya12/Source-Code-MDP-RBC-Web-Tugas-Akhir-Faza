function catatDataFirebase() {
  var ss = SpreadsheetApp.getActiveSpreadsheet();
  var sheetMDP = ss.getSheetByName("MDP");
  var sheetRBC = ss.getSheetByName("RBC");
  var sheetMaint = ss.getSheetByName("Log_Maintenance");
  
  // Buat sheet Log_Maintenance otomatis jika belum ada di Spreadsheet
  if (!sheetMaint) {
    sheetMaint = ss.insertSheet("Log_Maintenance");
    sheetMaint.appendRow([
      "Waktu Kejadian", "Tipe Sistem", "Status / Kategori", "Siklus Beruntun",
      "Iradiasi (W/m2)", "Suhu Panel (°C)", "Vpv (V)", "Ppv Aktual (W)",
      "Ppv Potensi (W)", "Rasio PR (%)", "Diagnosa & Rekomendasi Tindakan"
    ]);
  }
  
  var dbUrl = "https://test-web-ta-e92b2-default-rtdb.asia-southeast1.firebasedatabase.app"; 

  try {
    var beatResponse = UrlFetchApp.fetch(dbUrl + "/status/last_beat.json");
    var currentBeat = JSON.parse(beatResponse.getContentText());

    var response = UrlFetchApp.fetch(dbUrl + "/monitoring.json");
    var data = JSON.parse(response.getContentText());

    if (data && currentBeat !== null) {
      var isMDP = (data.tipe_sistem === "MDP");
      var targetSheet = isMDP ? sheetMDP : sheetRBC;
      
      if (targetSheet) {
        var lastRecordedBeat = targetSheet.getRange("AE1").getValue();
        var lastDataHash     = targetSheet.getRange("AF1").getValue();

        var currentDataHash = (data.waktu_update || "") + "_" + 
                              (data.pv_daya || 0) + "_" + 
                              (data.bat_tegangan || 0) + "_" + 
                              (data.bat_soc || 0) + "_" + 
                              (data.beban_daya || 0) + "_" + 
                              (data.status_pv_kondisi || "Normal");

        if (String(currentBeat) !== String(lastRecordedBeat) && currentDataHash !== String(lastDataHash)) {
          
          var waktuReal = new Date();
          var formattedTime = data.waktu_update || Utilities.formatDate(waktuReal, "Asia/Makassar", "yyyy-MM-dd HH:mm:ss");
          var stateTerkini = isMDP ? (data.mdp_state_aktual || "-") : (data.rbc_state || "-");
          var statusPV = data.status_pv_kondisi || "Normal";
          var pAktual = Number(data.pv_daya || 0);
          var pPotensi = Number(data.pv_daya_potensi || 0);
          var prPersen = data.pv_pr_persen !== undefined ? Number(data.pv_pr_persen) : (pPotensi > 10 ? (pAktual / pPotensi) * 100 : 100);
          var streak = Number(data.anomali_streak || 0);
          var diagnosa = data.diagnosa_maintenance || "-";

          var rowData = [
            // --- KOLOM A s/d U ---
            formattedTime,                  // A: Waktu
            data.tipe_sistem || "-",        // B: Tipe (MDP / RBC)
            stateTerkini,                   // C: State
            data.action_terkini || "-",     // D: Action
            data.pv_tegangan || 0,          // E: Vpv (V)
            data.pv_arus || 0,              // F: Ipv (A)
            pAktual,                        // G: Ppv Aktual (W)
            data.bat_tegangan || 0,         // H: Vbat (V)
            data.bat_arus || 0,             // I: Ibat (A)
            data.bat_daya || 0,             // J: Pbat (W)
            data.bat_soc || 0,              // K: SoC (%)
            data.suhu_baterai || 0,         // L: Suhu Baterai (°C)
            data.beban_tegangan || 0,       // M: Vload (V)
            data.beban_arus || 0,           // N: Iload (A)
            data.beban_daya || 0,           // O: Pload (W)
            data.beban_pf || 0,             // P: PF Load
            data.relay1_status || "OFF",    // Q: Relay 1
            data.relay2_status || "OFF",    // R: Relay 2
            data.relay3_status || "OFF",    // S: Relay 3
            data.relay4_status || "OFF",    // T: Relay 4
            data.keterangan || "-",         // U: Keterangan Pemicu

            // --- KOLOM V s/d AD (Lengkap dengan Energi & Anomali) ---
            statusPV,                       // V: Status Kondisi PV
            data.iradiasi || 0,             // W: Iradiasi (W/m2)
            data.suhu_panel || 0,           // X: Suhu Panel (°C)
            pPotensi,                       // Y: Ppv Potensi (W)
            data.pv_daya_efektif || 0,      // Z: Ppv Efektif (W)
            data.pv_energi || 0,            // AA: Epv (Wh)
            data.bat_energi || 0,           // AB: Ebat (Wh)
            data.beban_energi || 0,         // AC: Eload (Wh)
            streak                          // AD: Siklus Anomali Beruntun
          ];

          targetSheet.appendRow(rowData);
          targetSheet.getRange("AE1").setValue(currentBeat);
          targetSheet.getRange("AF1").setValue(currentDataHash);

          // Jika terdeteksi Shading atau PERLU_MAINTENANCE, catat juga ke sheet Log_Maintenance
          if (statusPV.indexOf("Shading") >= 0 || statusPV.indexOf("MAINTENANCE") >= 0) {
            sheetMaint.appendRow([
              formattedTime,
              data.tipe_sistem || "MDP",
              statusPV,
              streak,
              data.iradiasi || 0,
              data.suhu_panel || 0,
              data.pv_tegangan || 0,
              pAktual,
              pPotensi,
              Number(prPersen).toFixed(1),
              diagnosa
            ]);
          }
        }
      }
    }

    // Jalankan sinkronisasi otomatis dari Spreadsheet ke Firebase Cloud jika node riwayat belum lengkap
    sinkronisasiSheetKeCloud(ss, dbUrl);

  } catch(e) {
    Logger.log("Error: " + e);
  }
}

// FUNGSI SINKRONISASI DATA SPREADSHEET KE WEB (AGAR SEMUA DEVICE MEMILIKI HISTORI LENGKAP DARI SPREADSHEET)
function sinkronisasiSheetKeCloud(ss, dbUrl) {
  var props = PropertiesService.getScriptProperties();
  var lastSyncRowMDP = Number(props.getProperty("SYNC_ROW_MDP") || "0");
  var sheetMDP = ss.getSheetByName("MDP");
  if (!sheetMDP) return;

  var lastRow = sheetMDP.getLastRow();
  if (lastRow <= 1 || lastRow === lastSyncRowMDP) return;

  // Ambil maksimal 60 baris terakhir dari Sheet MDP untuk disinkronkan ke Web Tabel
  var startRow = Math.max(2, lastRow - 59);
  var numRows = lastRow - startRow + 1;
  var values = sheetMDP.getRange(startRow, 1, numRows, 30).getValues();

  var batchPayload = {};
  for (var i = 0; i < values.length; i++) {
    var r = values[i];
    if (!r[0]) continue;
    var waktuStr = (r[0] instanceof Date) 
      ? Utilities.formatDate(r[0], "Asia/Makassar", "yyyy-MM-dd HH:mm:ss") 
      : String(r[0]).trim();
    if (!waktuStr.match(/^\d{4}-\d{2}-\d{2}/)) continue;

    var safeKey = waktuStr.replace(/\s+/g, "_").replace(/:/g, "-");
    batchPayload[safeKey] = {
      waktu_update: waktuStr,
      tipe_sistem: String(r[1] || "MDP"),
      mdp_state_aktual: String(r[2] || "-"),
      action_terkini: String(r[3] || "-"),
      mdp_action_aktual: String(r[3] || "-"),
      pv_tegangan: Number(r[4] || 0),
      pv_arus: Number(r[5] || 0),
      pv_daya: Number(r[6] || 0),
      bat_tegangan: Number(r[7] || 0),
      bat_arus: Number(r[8] || 0),
      bat_daya: Number(r[9] || 0),
      bat_soc: Number(r[10] || 0),
      suhu_baterai: Number(r[11] || 0),
      beban_tegangan: Number(r[12] || 0),
      beban_arus: Number(r[13] || 0),
      beban_daya: Number(r[14] || 0),
      beban_pf: Number(r[15] || 0),
      relay1_status: String(r[16] || "OFF"),
      relay2_status: String(r[17] || "OFF"),
      relay3_status: String(r[18] || "OFF"),
      relay4_status: String(r[19] || "OFF"),
      keterangan: String(r[20] || "-"),
      status_pv_kondisi: String(r[21] || "Normal"),
      iradiasi: Number(r[22] || 0),
      suhu_panel: Number(r[23] || 0),
      pv_daya_potensi: Number(r[24] || r[6] || 0),
      pv_daya_efektif: Number(r[25] || r[6] || 0),
      pv_energi: Number(r[26] || 0),
      bat_energi: Number(r[27] || 0),
      beban_energi: Number(r[28] || 0),
      anomali_streak: Number(r[29] || 0)
    };
  }

  UrlFetchApp.fetch(dbUrl + "/riwayat_sensor.json", {
    method: "patch",
    contentType: "application/json",
    payload: JSON.stringify(batchPayload)
  });

  props.setProperty("SYNC_ROW_MDP", String(lastRow));
}