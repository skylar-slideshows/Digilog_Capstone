# Financials Draft

> Team-review draft for translation into `report.tex`. External prices were verified on
> December 2, 2026. Commercial-production fields remain variables until supplier quotes, labor
> studies, and an approved selling-price assumption are available.

## 1. Project Budget and Actual Expenditures

The finance workbook records **$15,830.16** in receipt charges and **$570.00** in unreceipted
team estimates. One Amazon order also used **$36.63** in rewards as a payment method. The total
acquired-resource value was therefore **$16,436.79**. Of that amount, **$2,445.80** was assigned
to unused JLCPCB boards and excluded from the constructed console. The resulting **attributed
prototype cost is $13,990.99**.

\[
\$15{,}830.16+\$570.00+\$36.63-\$2{,}445.80=\$13{,}990.99
\]

The attributed total contains **$13,420.99** supported by receipts and **$570.00** estimated for
jumper wires, harnesses, acrylic, the master display, mounting hardware, and printer filament.
The estimates are retained because the team reports that these items were used, but they are
identified separately from receipt-supported expenditures.

| Attributed cost category | Cost | Share |
|---|---:|---:|
| Components, fabricated parts, and other items | $10,238.01 | 73.2% |
| Shipping | $1,293.49 | 9.2% |
| Tariffs, import charges, and customs | $2,152.12 | 15.4% |
| Sales tax | $307.37 | 2.2% |
| **Attributed prototype cost** | **$13,990.99** | **100.0%** |

Shipping plus tariffs and customs totaled **$3,445.61**, or **24.6%** of attributed cost. This
burden reflects many low-volume international orders and is a significant prototype cost driver.

The repository does not identify the capstone funding amount actually awarded. The proposal
estimated $1,105.94 for a 16-channel build and requested $1,437.72 after contingency, but those
figures excluded logistics, tax, several missing items, and on-hand inventory and appear inside
an unresolved proposal draft. They are planning estimates, not an allocated budget; no budget
variance is reported without the award record.

## 2. Prototype Bill of Materials

The following procurement classes reconcile exactly to the attributed total without assigning
mixed invoices to unsupported functional categories.

| Procurement class | Cost | Accounting treatment |
|---|---:|---|
| Separated PCB/stencil and assembly charges | $518.64 | JLCPCB invoices with a documented split |
| Populated-board charges not separable into PCB, assembly, and parts | $4,012.62 | Retained as combined PCBA cost |
| JLCPCB shipping, tariff/customs, and tax | $2,541.62 | Landed-cost burden |
| Non-JLC electronic components and displays | $5,346.27 | Supplier invoices and allocated items |
| Panels, interconnect, hardware, and prototyping supplies | $1,571.84 | Mechanical and integration purchases |
| **Total** | **$13,990.99** | |

The current hardware records provide subsystem quantities but not a complete cost split:

| Subsystem | Attributed build evidence | Cost limitation |
|---|---|---|
| Digital control and user interface | Four bucket-control, four logic, four DAC, four fader, 164 LED-ring, and master-control boards; displays and panel controls | Several populated-board invoices combine fabrication, assembly, and parts |
| Analog channel path | Four routing boards; 16 input cards (4 mic, 12 line); 16 fader-VCA cards; 8 EQ and 14 sends cards | The attributed build is not a complete 16-of-each production configuration |
| Dynamics | Compressor schematics and production BOM exist | No compressor-board production order is identified in attributed JLCPCB purchases |
| Master, I/O, and metering | Master, master-control, master-I/O, and meter designs | Master order combines several designs; some boards were bare or unpopulated |
| Mechanical and interconnect | SendCutSend panels, acrylic, fasteners, ribbon cables, headers, and harnesses | Prototype construction is not a production enclosure BOM |

JLCPCB accounts for **$7,072.88** of attributed cost. Its invoices leave **$4,012.62** of
populated-board charges unsplit; allocating that amount more precisely would create false
precision. The $10,238.01 item subtotal also contains spares, development tools, replacement
orders, and design iterations. Removing identifiable tooling produces a **$10,023.82 provisional
materials ceiling**, not a production unit BOM.

## 3. Engineering and Manufacturing Labor

Three financial measures are kept separate:

\[
C_{\text{prototype}}=\$13{,}990.99
\]

\[
C_{\text{development}}=C_{\text{prototype}}+H_sR_s
\]

\[
C_{\text{commercial}}(Q)=C_{\text{COGS}}(Q)+
\frac{C_{\text{NRE}}+C_{\text{tooling}}}{Q}
\]

Here, \(H_s\) is total student engineering time and \(R_s\) is the selected economic labor rate.
Both remain team-supplied variables. The resulting development cost values design, PCB layout,
firmware, software, fabrication, testing, documentation, and project management without adding
student labor to the capstone cash budget.

Commercial NRE includes design-for-manufacture, redesign, compliance, production documentation,
fixtures, and validation. Recurring production labor includes assembly, wiring, enclosure
integration, programming, calibration, test, quality control, packaging, and rework. Only
recurring labor belongs in unit COGS; NRE and tooling are amortized over production quantity \(Q\).

## 4. Competitive and Economic Analysis

Public prices establish market context, not product equivalence. Digilog is a prototype cost;
all comparison figures are commercial retail prices.

| System | Channels | Price basis | Analog path | Recall / automation | Processing, routing, and controls |
|---|---:|---:|---|---|---|
| Digilog | 16 | **$13,990.99 attributed prototype cost** | Yes | Digital state and automation architecture | Recallable EQ, gain/pan and routing; compressor integration incomplete; dedicated surface |
| WesAudio modular example | 16 | **$29,896.20 retail configuration** | Yes | Total recall and DAW automation | Level, 4-band EQ, and compression; no preamps, console summing/routing, master section, or unified console surface |
| SSL ORIGIN | 32 | **$59,999 retail** | Yes | No built-in console recall or automation; DAW workflow | Per-channel 4-band EQ, 16 buses, master bus compressor, full physical surface |
| SSL Oracle | 24 | **$149,999 retail** | Yes | Instant recall; SSL automation/DAW integration | 4-band channel EQ, extensive routing, integrated master dynamics, motorized surface |
| SSL Odyssey | 24+8 | **Starting at $295,000 retail** | Yes | Instant recall and O-Motion automation | Channel EQ and dynamics, extensive routing, dual motorized faders, large-format surface |

The WesAudio example comprises one 16-channel ngLEVELER at $1,954.15, eight two-channel HYPERION
EQs at $1,274.15 each, sixteen single-channel MIMAS compressors at $934.15 each, and three
10-slot TITAN chassis at $934.15 each. The total is **$29,896.20**. It is a modular processing
comparison, not a complete console.

Digilog demonstrates recallable analog-console functions at a one-off attributed cost below the
retail prices of the comparison systems. Commercial feasibility cannot be inferred directly from
that difference because the prototype total excludes economic labor, a production enclosure,
certification, warranty, distribution, overhead, and margin.

The measured full-channel path produced approximately **0.0025% THD at 1 kHz**, an estimated
integrated noise level near **-78 dBu**, and approximately **±0.1 dB frequency response from
60 Hz to 4 kHz**. The last figure is a limited mid-band result from a 44.1 kHz impulse-response
test through a Focusrite interface. The trace was approximately 0.5 dB down near 20 Hz, rolled
off above roughly 5 kHz, and included noise-related variation; it does not establish ±0.1 dB
flatness across 20 Hz--20 kHz. These measurements validate the architecture's ability to produce
low-distortion analog processing while identifying noise and bandwidth characterization as
areas for further work.

## 5. Design for Cost Reduction

The console should be converted from a prototype purchase history into a frozen, installed BOM.
Spare parts, development tools, unused boards, replacement orders, and first revisions should be
classified as NRE rather than recurring unit material.

The design uses many small PCBs and inter-board connections. Meter boards are a specific
consolidation candidate. For any consolidation, savings must include removed boards, connectors,
cables, assembly, and test time, less the larger replacement board, redesign NRE, and any yield or
serviceability penalty:

\[
\Delta C_{\text{board}}(Q)=
C_{\text{removed}}(Q)-C_{\text{replacement}}(Q)
-\frac{C_{\text{redesign}}}{Q}
\]

Panelizing repeated boards, combining validated orders, and buying standard components in
production quantities can reduce setup charges and manual handling. Connector families,
fasteners, cable assemblies, passive values, and board dimensions should be standardized.
A sheet-metal production enclosure should replace prototype acrylic and individually fabricated
parts after EMI, thermal, service, and assembly review.

Observed prototype purchases provide a VCA cost baseline: AS2180 devices were $7.69 per VCA,
THAT2180 devices were $10.81 per VCA, and SSI2164 devices were $3.77 per quad package, or about
$0.94 per VCA element, before landed costs. An equivalent MDAC design is not present in the
repository. A valid comparison must match gain range, resolution, headroom, bandwidth, THD+N,
noise, temperature range, and channel count:

\[
\Delta C_{\text{VCA-MDAC}}(Q)=
C_{\text{MDAC path}}(Q)-C_{\text{VCA+CV-DAC path}}(Q)
\]

The comparison must include references, buffers, control filtering, PCB area, placement,
calibration, power, and assembly rather than IC prices alone. The VCA architecture offers a
testable cost-reduction hypothesis, but no MDAC savings amount is claimed without a matched BOM.
Available AS2180- and SSI2164-based options should also be qualified against the discontinued
THAT2180 design for cost, lifecycle, and measured performance.

Finally, the historical **24.6%** shipping/import burden should be treated as a prototype stress
case. Consolidated international orders and domestic manufacturing quotes should be compared on
total landed cost, including freight, tariffs, labor, yield, and lead time.

## 6. Commercial Manufacturing Feasibility

The production model is evaluated at \(Q=\{10,100,1000\}\) consoles. For component \(i\), let
\(n_i\) be units per console, \(m_i\) the supplier pack size, and \(p_i(Q)\) the quoted price:

\[
C_{\text{parts}}(Q)=\frac{1}{Q}\sum_i
\left\lceil\frac{Qn_i}{m_i}\right\rceil m_i p_i(Q)
\]

For board \(b\), \(S_b(Q)\) is setup cost, \(n_b\) is boards per console, \(f_b(Q)\) is fabrication
cost, and \(a_b(Q)\) is assembly cost:

\[
C_{\text{PCB}}(Q)=\frac{1}{Q}\sum_b
\left[S_b(Q)+Qn_b\left(f_b(Q)+a_b(Q)\right)\right]
\]

For any manufacturing stage with expected first-pass yield \(y(Q)\), the affected cost is
adjusted as \(C_{\text{yield}}(Q)=C_{\text{affected}}(Q)/y(Q)\).

The quantity table is intentionally variable-based until quotes and labor studies are available.

| Per-unit measure | 10 units | 100 units | 1,000 units |
|---|---:|---:|---:|
| Electronic components | \(C_e(10)\) | \(C_e(100)\) | \(C_e(1000)\) |
| PCB fabrication and assembly | \(C_p(10)\) | \(C_p(100)\) | \(C_p(1000)\) |
| Enclosure and mechanical | \(C_m(10)\) | \(C_m(100)\) | \(C_m(1000)\) |
| Production labor | \(H_l(10)R_l\) | \(H_l(100)R_l\) | \(H_l(1000)R_l\) |
| Test and calibration | \(H_t(10)R_t\) | \(H_t(100)R_t\) | \(H_t(1000)R_t\) |
| Inbound shipping and import | \(C_s(10)\) | \(C_s(100)\) | \(C_s(1000)\) |
| Manufacturing overhead and warranty | \(C_o(10)\) | \(C_o(100)\) | \(C_o(1000)\) |
| **Recurring COGS** | \(C_{\text{COGS}}(10)\) | \(C_{\text{COGS}}(100)\) | \(C_{\text{COGS}}(1000)\) |
| NRE and tooling per unit | \((N+T)/10\) | \((N+T)/100\) | \((N+T)/1000\) |
| **Commercial program cost per unit** | \(C_u(10)\) | \(C_u(100)\) | \(C_u(1000)\) |
| Net selling price | \(P_{10}\) | \(P_{100}\) | \(P_{1000}\) |
| Gross margin on recurring COGS | \((P_{10}-C_{\text{COGS}}(10))/P_{10}\) | \((P_{100}-C_{\text{COGS}}(100))/P_{100}\) | \((P_{1000}-C_{\text{COGS}}(1000))/P_{1000}\) |

The model requires a frozen 16-channel configuration, complete off-board and mechanical BOM,
supplier quotes, assembly/test time studies, expected yield and rework, packaging and freight,
NRE/tooling estimates, and net manufacturer selling price. Numerical totals or margins before
these inputs exist would not be verified manufacturing projections.

Once those inputs exist, approximate break-even quantity is:

\[
Q_{\text{BE}}=
\left\lceil
\frac{C_{\text{NRE}}+C_{\text{tooling}}}
{P_{\text{net}}-C_{\text{COGS}}}
\right\rceil
\]

## 7. Financial Conclusion

The team produced a 16-channel digitally controlled analog-console prototype with an attributed
cost of **$13,990.99**, of which **95.9%** is receipt-supported. The architecture achieved low
measured distortion while adding digital control and recall to an analog signal path. Its
economic value is therefore demonstrated as a functioning architecture, not as a direct
$13,990.99 substitute for a commercial console.

The strongest cost-reduction opportunities are a production-specific installed BOM, board and
meter consolidation, panelization, standardized interconnect, lifecycle-qualified VCA choices,
production mechanical design, and fewer international shipments. Commercial competitiveness
remains credible but unproven until the variable-based 10/100/1,000-unit model is populated with
matched supplier quotes, labor studies, NRE, yield, and selling-price inputs.

## Unresolved Data Requirements for Team Review

- Awarded capstone budget, if a formal allocation was issued.
- Total student engineering hours and selected economic labor rate.
- Frozen production configuration, including EQ, sends, compressor, metering, and fader scope.
- PCB/assembly, component, enclosure, harness, packaging, and freight quotes at 10/100/1,000 units.
- Assembly, programming, calibration, test, and rework time studies.
- Yield, warranty reserve, NRE, tooling, compliance, and net selling-price assumptions.
- Matched VCA and MDAC channel BOMs if quantified architecture savings are required.

## References

1. Digilog team, `Written/FINANCES/FINANCES.xlsx`, supporting receipts, and JLCPCB allocation
   instructions, accessed December 2, 2026.
2. Digilog team, `Written/REPORT/report.tex`, measured prototype performance, accessed
   December 2, 2026.
3. Solid State Logic, “ORIGIN”; Tape Op, “ORIGIN 16- and 32-channel Consoles”; Sweetwater,
   “Solid State Logic ORIGIN 32-channel Analog Studio Console,” $59,999,
   https://solidstatelogic.com/products/origin,
   https://tapeop.com/reviews/gear/140/origin-16-and-32-channel-consoles, and
   https://www.sweetwater.com/store/detail/OriginSSL--solid-state-logic-origin-analog-studio-console.
4. Solid State Logic, “Oracle”; Sweetwater, “Oracle 24-channel Analog Console,” $149,999,
   https://solidstatelogic.com/products/oracle and
   https://www.sweetwater.com/store/detail/Oracle24--solid-state-logic-oracle-24-channel-analog-console.
5. Solid State Logic, “Odyssey”; Sound On Sound, “Solid State Logic Odyssey,” starting at
   $295,000, https://solidstatelogic.com/products/odyssey and
   https://www.soundonsound.com/reviews/solid-state-logic-odyssey.
6. WesAudio, “ngLEVELER”; B&H Photo, listed at $1,954.15,
   https://wesaudio.com/product/ngleveler/ and
   https://www.bhphotovideo.com/c/product/1642553-REG/wesaudio_ngleveler_16_channel_next_gen_leveler.html.
7. B&H Photo, WesAudio HYPERION two-channel EQ, listed at $1,274.15,
   https://www.bhphotovideo.com/c/product/1642549-REG/wesaudio_hyperion_fully_analog_parametric_eq.html.
8. B&H Photo, WesAudio MIMAS single-channel compressor, listed at $934.15,
   https://www.bhphotovideo.com/c/product/1642551-REG/wesaudio_mimas_1176_style_analog_compressor_with.html.
9. B&H Photo, WesAudio TITAN 10-slot chassis, listed at $934.15,
   https://www.bhphotovideo.com/c/product/1642557-REG/wesaudio_titan_ng500_recall_chassis_up.html.
10. THAT Corporation, “Digital Control of Analog Gain: VCA vs. MDAC,” Design Note 02,
    https://thatcorp.com/datashts/dn02.pdf.
