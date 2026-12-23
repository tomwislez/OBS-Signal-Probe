# OBS Signal Probe
 
An OBS Studio filter for Windows that watches your sources and warns you when a signal goes wrong.
 
## What it does
 
- Detects **black** video, **frozen** video (including frames that stop arriving) and **silent** audio.
- Shows live status and settings in a web dashboard at `http://localhost:8080/`. Listening port can be changed in %USER%\AppData\Roaming\obs-studio\plugin_config\plugin-signal-probe\config.json
- Sends **Slack** and **Microsoft Teams** alerts when an alarm starts and clears. Use either or both.
- Lets you choose per source which alarm types send a notification.
 
Video detection works with:
 
- I420, I422, I444
- NV12
- YUY2, YVYU, UYVY
- RGBA, BGRA, BGRX
- V210
 
Some sources, such as browser and screen capture, do not work (yet). They send their frames directly to the GPU, so the filter does not receive them.
 
> **Security note:** the dashboard has no login and listens on all network interfaces. Anyone who can reach the port can change settings. Only use it on a trusted network, or block the port with a firewall.
 
**SCREENSHOTS**
<img width="1913" height="405" alt="image" src="https://github.com/user-attachments/assets/2a97395b-f671-4382-8715-3e313a70e438" />
<img width="1913" height="643" alt="image" src="https://github.com/user-attachments/assets/b1bc489f-05f6-42ee-b7ef-56123eed6194" />
<img width="1913" height="565" alt="image" src="https://github.com/user-attachments/assets/a49d131d-df2c-4898-a3e1-f8b7a35e09f2" />
<img width="1121" height="939" alt="image" src="https://github.com/user-attachments/assets/aaad80ed-589e-4149-904f-893322b20261" />


## HTTP API

| URL | Returns |
| --- | --- |
| `http://<obs-pc-ip>:<signal-probe-port>/alarms` | Active alarms per source |
| `http://<obs-pc-ip>:<signal-probe-port>/status` | Full status and settings per source |

Example `/alarms` response:

```json
{"any":true,"sources":{"Media 3":{"freeze":true,"black":false,"silence":false}}}
```

`any` is `true` when at least one source has an alarm.

## Bitfocus Companion

You could make a Companion integration with its Generic HTTP connection.

1. In Companion, create a custom variable called `signal_probe`.
2. Add a **Generic HTTP** connection.
3. Add a trigger with a time interval of 1 second. As its action, send a **GET** to `http://<obs-pc-ip>:<signal-probe-port>/alarms` and store the response in `signal_probe`.
4. Then add an expression variable:
   Expression for one source and alarm type (`freeze`, `black` or `silence`):
   ```
   jsonpath($(custom:signal_probe), '$.sources["Media 3"].freeze')
   ```
   Expression for any alarm on any source:
   ```
   jsonpath($(custom:signal_probe), '$.any')
   ```
   The source name must match the name in OBS exactly.
 
## Install
 
Requires OBS Studio 33 or newer.
 
1. Download `plugin-signal-probe.zip` from the [latest release](https://github.com/tomwislez/OBS-Signal-Probe/releases/latest).
2. Unzip it into `C:\ProgramData\obs-studio\plugins`. You should end up with:
 
   ```
   C:\ProgramData\obs-studio\plugins\plugin-signal-probe\
       plugin-signal-probe.dll
       data\
   ```
 
3. Restart OBS and check in the Plugin Manager that the plugin is loaded.
 
## Use
 
1. Right-click a source, choose **Filters**, and add **Signal Probe**.
2. Click **Open Signal Monitor Dashboard...** in the filter settings, or use **Tools > Signal Monitor Dashboard**.
3. In the dashboard, open the settings (gear icon) to tune detection and set up notifications.
 
## Notifications
 
In the dashboard under **Notifications**, enable Slack, Teams or both, paste the webhook URL and click **Save notification settings**. Then use the test button for each service. The extra message text is added to alerts for both.
 
### Slack
 
Create an [incoming webhook](https://docs.slack.dev/messaging/sending-messages-using-incoming-webhooks/) and copy its URL.
 
### Microsoft Teams
 
1. In the Teams **Workflows** app, create a flow from a webhook template, for a channel or a group chat.
2. Check that the posting step points to the channel or chat you want.
3. Copy the webhook URL.
 
The workflow belongs to the account that created it. Add a co-owner so alerts keep working if that account goes away.
 
Webhook URLs can be up to 511 characters.
 
## Build it yourself
 
This uses the official [OBS plugin template](https://github.com/obsproject/obs-plugintemplate). See its [Quick Start Guide](https://github.com/obsproject/obs-plugintemplate/wiki/Quick-Start-Guide) for details.
 
1. Clone both repositories:
 
   ```
   git clone https://github.com/obsproject/obs-plugintemplate
   git clone https://github.com/tomwislez/OBS-Signal-Probe
   ```
 
2. Copy the `src` and `data` folders from `OBS-Signal-Probe` into `obs-plugintemplate`, overwriting existing files.
3. In the template's `buildspec.json`, set `"name"` to `"plugin-signal-probe"`.
4. In `CMakeLists.txt`, replace the `target_sources` line with:
 
   ```cmake
   target_sources(${CMAKE_PROJECT_NAME} PRIVATE
     src/plugin-main.c
     src/signal-monitor-filter.c
     src/detection.c
     src/dispatcher.c
     src/notify.c
     src/notify-slack.c
     src/notify-teams.c
     src/config.c)
   ```
 
   In `CMakePresets.json`, set `ENABLE_FRONTEND_API` to `true`:
 
   ```jsonc
   "configurePresets": [
       {
         "name": "template",
         "hidden": true,
         "cacheVariables": {
           "ENABLE_FRONTEND_API": true,
           "ENABLE_QT": false
         }
         //...
   ```
 
5. Build from the `obs-plugintemplate` folder:
 
   ```
   cmake --preset windows-x64
   cmake --build --preset windows-x64
   ```
 
6. In `build_x64\rundir\RelWithDebInfo`, you'll find `plugin-signal-probe.dll` and a `plugin-signal-probe` folder with the data files. Put them together like this:
 
   ```
   C:\ProgramData\obs-studio\plugins\plugin-signal-probe\
       plugin-signal-probe.dll
       data\
   ```
 
## License
 
GPL-2.0-or-later, see [LICENSE](LICENSE).
 
