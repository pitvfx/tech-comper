-- Nutzer-Expression (Lua-Syntax): Reprojektions-Cleanup, Variante mit Kameramatrix
--            cam(f, 9..17) = Rotationsmatrix Kamera->Welt (row-major), vom Host berechnet
-- Eingaben:  x, y, width, height, frame, offset
--            pix(f, c, ix, iy)  c: 0=R 1=G 2=B 3=depth (cm, Kamera-Z)
--            cam(f, k)          k: 0 focal, 1 sensor_w, 2 sensor_h, 3-5 pos, 6-8 rot (Grad, xzy)
-- Rueckgabe: r, g, b, a   (a = Anteil gueltiger Samples)

local d = pix(frame, 3, x, y)
if not (d > 0 and d < 1e30) then return 0, 0, 0, 0 end

local fc = cam(frame, 0)
-- Pixel -> Kamera-Raum (Kamera schaut entlang -Z, Tiefe = Kamera-Z)
local vx = ((x + 0.5) / width - 0.5) * cam(frame, 1) / fc * d
local vy = (0.5 - (y + 0.5) / height) * cam(frame, 2) / fc * d
local vz = -d
-- Kamera -> Welt mit vom Host bereitgestellter Matrix cam(frame, 9..17)
local wx = cam(frame, 9)  * vx + cam(frame, 10) * vy + cam(frame, 11) * vz + cam(frame, 3)
local wy = cam(frame, 12) * vx + cam(frame, 13) * vy + cam(frame, 14) * vz + cam(frame, 4)
local wz = cam(frame, 15) * vx + cam(frame, 16) * vy + cam(frame, 17) * vz + cam(frame, 5)

local sr, sg, sb, n = 0, 0, 0, 0
for f = frame - offset, frame + offset do
  repeat -- "repeat ... until true" + break = continue
    if f == frame then break end
    -- Welt -> Kamera des Offset-Frames:  R^T = Rx^T * Rz^T * Ry^T
    local qx, qy, qz = wx - cam(f, 3), wy - cam(f, 4), wz - cam(f, 5)
    qx, qy, qz = cam(f, 9)  * qx + cam(f, 12) * qy + cam(f, 15) * qz,
                 cam(f, 10) * qx + cam(f, 13) * qy + cam(f, 16) * qz,
                 cam(f, 11) * qx + cam(f, 14) * qy + cam(f, 17) * qz
    if qz >= 0 then break end
    local z = -qz
    local ff = cam(f, 0)
    local px = ((qx * ff / z) / cam(f, 1) + 0.5) * width - 0.5
    local py = (0.5 - (qy * ff / z) / cam(f, 2)) * height - 0.5
    if px < 0 or py < 0 or px > width - 1 or py > height - 1 then break end
    -- Verdeckungstest mit naechstem Tiefenwert
    local dn = pix(f, 3, floor(px + 0.5), floor(py + 0.5))
    if abs(dn - z) > 0.01 * z then break end
    -- Bilinear sampeln
    local x0, y0 = floor(px), floor(py)
    local x1, y1 = min(x0 + 1, width - 1), min(y0 + 1, height - 1)
    local fx, fy = px - x0, py - y0
    local w00, w10 = (1 - fx) * (1 - fy), fx * (1 - fy)
    local w01, w11 = (1 - fx) * fy, fx * fy
    sr = sr + w00 * pix(f, 0, x0, y0) + w10 * pix(f, 0, x1, y0) + w01 * pix(f, 0, x0, y1) + w11 * pix(f, 0, x1, y1)
    sg = sg + w00 * pix(f, 1, x0, y0) + w10 * pix(f, 1, x1, y0) + w01 * pix(f, 1, x0, y1) + w11 * pix(f, 1, x1, y1)
    sb = sb + w00 * pix(f, 2, x0, y0) + w10 * pix(f, 2, x1, y0) + w01 * pix(f, 2, x0, y1) + w11 * pix(f, 2, x1, y1)
    n = n + 1
  until true
end

if n == 0 then return 0, 0, 0, 0 end
return sr / n, sg / n, sb / n, n / (2 * offset)
