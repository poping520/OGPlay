// Match CMAKE_SYSTEM_NAME; an override supports builds prepared on another host. `npm run build:android`
// targets Android without one.
export const targetPlatform = process.env.OGPLAY_WEBUI_PLATFORM ??
  (process.env.npm_lifecycle_event === 'build:ios' ? 'iOS' : process.env.npm_lifecycle_event === 'build:android' ? 'Android' :
    ({ win32: 'Windows', darwin: 'Darwin', linux: 'Linux' })[process.platform]);
if (!['Windows', 'Darwin', 'Linux', 'Android', 'iOS'].includes(targetPlatform)) {
  throw new Error(`Unsupported Web UI target platform: ${targetPlatform}`);
}
export const phone = targetPlatform === 'Android' || targetPlatform === 'iOS';
export const webuiApps = phone ? ['gui'] : ['gui', 'dashboard', 'controls'];
export const webuiOutDir = app => phone ? `../data/webui/${targetPlatform.toLowerCase()}/${app}` : `../data/webui/${app}`;
