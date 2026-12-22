%% Single-transformer H-bridge SPWM inverter (EGS002-style) - base MATLAB, no toolboxes
clear; clc; close all;

%% ---------------- Parameters (edit these) ----------------
Vbat  = 12;        % battery voltage [V]
f0    = 50;        % output frequency [Hz]
fsw   = 23.4e3;    % carrier frequency [Hz] (EGS002 default ~23.4 kHz)
m     = 0.95;      % modulation index (0..1)
n     = 220/12;    % transformer turns ratio (secondary/primary)
Rds   = 0.008;     % MOSFET Rds(on) incl. wiring [ohm] (IRF3205 ~0.008)
Rpri  = 0.05;      % primary winding resistance [ohm]
Rsec  = 6;         % secondary winding resistance [ohm] (small 600 mA xfmr)
Llk   = 20e-3;     % leakage inductance referred to secondary [H]
Cf    = 1e-6;      % other output capacitance [F] (set 0 if none)
Cx    = 0.1e-6;    % 0.1 uF 275 V AC cap across the load [F]
Ctot  = Cf + Cx;   % total capacitance in parallel with the load
Pload = 5;         % load power at 220 V [W]  (try 100 / 250)
Vrated= 220;

Rload = Vrated^2 / Pload;
Rs    = Rsec + (Rpri + 2*Rds)*n^2;     % total series R seen on secondary

%% ---------------- Time base ----------------
dt   = 0.5e-6;
Tend = 0.12;                           % 6 cycles
t    = 0:dt:Tend;
N    = numel(t);

%% ---------------- Unipolar SPWM gate logic ----------------
ref  = m*sin(2*pi*f0*t);
tri  = 2*abs(2*(t*fsw - floor(t*fsw + 0.5))) - 1;   % triangle, -1..1
A    = ref  > tri;                      % left leg high
B    = -ref > tri;                      % right leg high
vp   = Vbat*(double(A) - double(B));    % bridge voltage on primary
vs_src = n*vp;                          % referred to secondary

%% ---------------- Circuit: source -> Rs -> Llk -> node(Cf || Rload) ----------------
iL = zeros(1,N);  vo = zeros(1,N);
for k = 1:N-1
    diL = (vs_src(k) - Rs*iL(k) - vo(k)) / Llk;
    iL(k+1) = iL(k) + dt*diL;
    dvo = (iL(k+1) - vo(k)/Rload) / Ctot;      % semi-implicit Euler
    vo(k+1) = vo(k) + dt*dvo;
end

%% ---------------- Metrics (last 3 full cycles, steady state) ----------------
idx  = t >= Tend - 3/f0;
Vrms = sqrt(mean(vo(idx).^2));
Pout = mean(vo(idx).^2)/Rload;
Ipri = iL*n;                              % primary current = n * secondary current (so vp*Ipri = vs*iL)
Pin  = mean(vp(idx).*Ipri(idx));

% THD from FFT of whole steady-state window
x = vo(idx); x = x - mean(x);
L = numel(x);
w = 0.5 - 0.5*cos(2*pi*(0:L-1)/(L-1));   % Hann window (no toolbox)
X = abs(fft(x.*w))/L;
fx = (0:L-1)/(L*dt);
[~,i1] = min(abs(fx - f0));
fund = max(X(i1-2:i1+2));
harm = 0;
for h = 2:40
    ih = round(h*f0/(fx(2)));
    harm = harm + max(X(max(ih-2,1):ih+2))^2;
end
THD = 100*sqrt(harm)/fund;

fprintf('Output Vrms : %.1f V\n', Vrms);
fprintf('Output power: %.2f W\n', Pout);
fprintf('Input power : %.2f W  -> efficiency ~ %.0f %% (conduction loss only)\n', Pin, 100*Pout/Pin);
fprintf('THD (h2-h40): %.1f %%\n', THD);
fprintf('Battery current (avg): %.2f A\n', Pin/Vbat);

%% ---------------- Plots ----------------
figure('Name','Inverter simulation','Position',[100 100 900 750]);

subplot(3,1,1);
zi = t > 0.04 & t < 0.04 + 1e-3;           % zoom: 1 ms of switching
plot(t(zi)*1e3, vp(zi), 'LineWidth',1); grid on;
xlabel('t [ms]'); ylabel('V_{bridge} [V]'); title('H-bridge output (zoomed) - unipolar SPWM');

subplot(3,1,2);
plot(t*1e3, vo, 'LineWidth',1.2); grid on;
xlabel('t [ms]'); ylabel('V_{out} [V]');
title(sprintf('Output voltage across %g W load: %.1f V_{rms}, THD %.1f%%', Pload, Vrms, THD));

subplot(3,1,3);
semilogy(fx(1:floor(L/2)), X(1:floor(L/2))/fund, 'LineWidth',1); grid on;
xlim([0 3*fsw]); xlabel('f [Hz]'); ylabel('relative magnitude'); title('Output spectrum');
