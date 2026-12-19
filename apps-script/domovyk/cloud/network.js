// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: AGPL-3.0-or-later
function controllerPost_(e) {
  try {
    const data =
      JSON.parse(e.postData.contents);

    const props =
      PropertiesService.getScriptProperties();

    // ==================================================
    // ЧАТ-ПОМІЧНИК (JSON-API, особистий ключ — у data.k)
    // ==================================================

    if (data.type === "assistant" || data.type === "assistant_confirm") {
      return ContentService
        .createTextOutput(
          JSON.stringify(assistantApi_(data))
        )
        .setMimeType(
          ContentService.MimeType.JSON
        );
    }

    // ==================================================
    // ЧИТАННЯ ЗНАЧЕНЬ ЗЗОВНІ (свій ключ у data.key, лише читання) — readApi.js
    // ==================================================

    if (data.type === "read_values") {
      return readValuesApi_(data);
    }

    // ==================================================
    // КОНСТРУКТОР ДОДАТКІВ (окремий проєкт, свій ключ у data.key) — customAppApi.js
    // ==================================================

    if (data.type === "custom_app_runner") {
      return customAppRunnerApi_(data);
    }

    // ==================================================
    // КЛЮЧ КОНТРОЛЕРА (?ck=…): знімки й ACK — лише з ним.
    // Ключ генерує майстер «Налаштувати»; поки не задано — приймаємо без
    // ключа (перехід: старі контролери ще не вміють його надсилати).
    // ==================================================

    if (!controllerKeyOk_(e)) {
      return ContentService
        .createTextOutput(JSON.stringify({ result: "error", message: "bad controller key" }))
        .setMimeType(ContentService.MimeType.JSON);
    }

    // ==================================================
    // ACK ВІД КОНТРОЛЕРА
    // ==================================================

    if (data.type === "ack") {
      let queue =
        JSON.parse(
          props.getProperty("command_queue") || "[]"
        );

      const results =
        data.results || [];

      let removed = 0;

      for (const ack of results) {
        const idx =
          queue.findIndex(
            cmd => cmd.id === ack.id
          );

        if (idx < 0)
          continue;

        if (ack.status === "ok") {
          queue.splice(idx, 1);
          removed++;
        }
        else {
          queue[idx].status = "error";
          queue[idx].lastError =
            ack.status;
        }
      }

      props.setProperty(
        "command_queue",
        JSON.stringify(queue)
      );

      return ContentService
        .createTextOutput(
          JSON.stringify({
            result: "ack_ok",
            removed: removed
          })
        )
        .setMimeType(
          ContentService.MimeType.JSON
        );
    }

    // ==================================================
    // ТЕЛЕМЕТРІЯ
    // ==================================================

    const controllerId =
      data.controllerId;

    let controllers =
      JSON.parse(
        props.getProperty("last_status") || "[]"
      );

    const idx =
      controllers.findIndex(
        c => c.controllerId === controllerId
      );

    data.lastUpdate =
      new Date().toISOString();

    // Прогноз Open-Meteo, взятий контролером зі своєї IP (з Google Open-Meteo
    // відповідає 429). У last_status його не кладемо: там ліміт ~9 КБ на значення
    if (data.forecast) {
      saveControllerForecast_(controllerId, data.forecast);
      delete data.forecast;
    }

    if (idx >= 0) {
      controllers[idx] = data;
    }
    else {
      controllers.push(data);
    }

    props.setProperty(
      "last_status",
      JSON.stringify(controllers)
    );

    saveHistory(data);

    // ==================================================
    // ПОВЕРТАЄМО ЧЕРГУ КОМАНД
    // ==================================================

    const queue =
      JSON.parse(
        props.getProperty("command_queue") || "[]"
      );

    const pending =
      queue.filter(
        cmd =>
          cmd.controllerId === controllerId &&
          cmd.status === "pending"
      );


    if (pending.length == 0) {
      return ContentService
        .createTextOutput(
          JSON.stringify({
            result: "ok",
            commands: []
          })
        )
        .setMimeType(ContentService.MimeType.JSON);
    }

    return ContentService
      .createTextOutput(
        JSON.stringify({
          result: "ok",
          commands: pending
        })
      )
      .setMimeType(
        ContentService.MimeType.JSON
      );
  }
  catch (err) {
    return ContentService
      .createTextOutput(
        JSON.stringify({
          result: "error",
          message: err.toString()
        })
      )
      .setMimeType(
        ContentService.MimeType.JSON
      );
  }
}
