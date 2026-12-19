// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: AGPL-3.0-or-later
const WATCHDOG_TIMEOUT_MIN = 10;
function watchdog()
{
  const props =
    PropertiesService.getScriptProperties();

  const controllers =
    JSON.parse(
      props.getProperty("last_status") || "[]"
    );

  const alerts =
    JSON.parse(
      props.getProperty("watchdog_alerts") || "{}"
    );

  const now = Date.now();

  controllers.forEach(c =>
  {
    if (!c.lastUpdate)
      return;

    const last =
      new Date(c.lastUpdate).getTime();

    const offline =
      (now - last) >
      WATCHDOG_TIMEOUT_MIN * 60 * 1000;

    const id =
      c.controllerId;

    const name =
      c.name || id;

    //--------------------------------------------------
    // OFFLINE
    //--------------------------------------------------

    if (offline)
    {
      if (!alerts[id])
      {
        sendTelegram(
          "❌ Контролер *" +
          name +
          "* не виходить на зв'язок більше " +
          WATCHDOG_TIMEOUT_MIN +
          " хв."
        );

        alerts[id] = true;
      }
    }

    //--------------------------------------------------
    // ONLINE AGAIN
    //--------------------------------------------------

    else
    {
      if (alerts[id])
      {
        sendTelegram(
          "✅ Контролер *" +
          name +
          "* знову онлайн."
        );

        delete alerts[id];
      }
    }
  });

  props.setProperty(
    "watchdog_alerts",
    JSON.stringify(alerts)
  );
}