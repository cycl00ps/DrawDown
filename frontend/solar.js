// NOAA solar position equations. The input time is a UTC instant.
// Output points towards the sun in SketchUp's east/north/up coordinates.
export function solarDirection(date, latitudeDegrees, longitude, northAngle = 0) {
  const minutes = date.getUTCHours() * 60 + date.getUTCMinutes() + date.getUTCSeconds() / 60;
  const year = date.getUTCFullYear();
  const yearStart = Date.UTC(year, 0, 1);
  const days = (Date.UTC(year + 1, 0, 1) - yearStart) / 86400000;
  const gamma = 2 * Math.PI / days * ((date.getTime() - yearStart) / 86400000 - 0.5);
  const equation = 229.18 * (0.000075 + 0.001868 * Math.cos(gamma) -
    0.032077 * Math.sin(gamma) - 0.014615 * Math.cos(2 * gamma) - 0.040849 * Math.sin(2 * gamma));
  const declination = 0.006918 - 0.399912 * Math.cos(gamma) + 0.070257 * Math.sin(gamma) -
    0.006758 * Math.cos(2 * gamma) + 0.000907 * Math.sin(2 * gamma) -
    0.002697 * Math.cos(3 * gamma) + 0.00148 * Math.sin(3 * gamma);
  const rad = degrees => degrees * Math.PI / 180;
  const hour = rad((minutes + equation + 4 * longitude) / 4 - 180);
  const latitude = rad(latitudeDegrees);
  const east = -Math.cos(declination) * Math.sin(hour);
  const north = Math.cos(latitude) * Math.sin(declination) -
    Math.sin(latitude) * Math.cos(declination) * Math.cos(hour);
  const up = Math.sin(latitude) * Math.sin(declination) +
    Math.cos(latitude) * Math.cos(declination) * Math.cos(hour);
  const angle = rad(northAngle);
  return [east * Math.cos(angle) + north * Math.sin(angle),
          north * Math.cos(angle) - east * Math.sin(angle), up];
}
