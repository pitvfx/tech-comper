#pragma once

// The DSL's float sin, cos, tan, exp, log, pow and atan2 (2026-12-08, the user's choice: own math
// instead of libm, so 8-wide kernels compute them 8 at a time). Each converts to double, computes
// there with fdlibm's reductions and polynomials (plain + - * /, floor and bit operations: no
// libm), and rounds once to float, so results are almost always the correctly rounded value, the
// same on every machine. The interpreter calls these; the JIT emits the same operations inline
// (scalar or 8 lanes), so both backends agree bit for bit (tests check every function on special
// values and millions of inputs). Accuracy (tested against double libm): within 1 float ulp; sin,
// cos and tan reduce exactly enough for |x| < 1.6e6 (beyond, the reduction loses bits and results
// are approximate, though still in [-1, 1] and deterministic). NaN arguments give themselves (for
// two, the first NaN of x then y), other NaN results the canonical quiet NaN. Doubles: below.
namespace tc::expr {

float ownSinF(float x);
float ownCosF(float x);
float ownTanF(float x);
float ownExpF(float x);
float ownLogF(float x);
float ownPowF(float x, float y);
float ownAtan2F(float y, float x);

// Doubles (2026-12-10, the same reasons): fdlibm's sin / cos kernels over a three-part reduction
// carried as a double-double, ln and exp through double-double arithmetic (tables of 97 and 32
// entries, exact products by fma), pow as exp(y * ln|x|) in double-double, atan2 as fdlibm's.
// Accuracy (tested against long double): within 1 ulp; tan within 2 (sin / cos, one division);
// sin, cos and tan exact enough for |x| < 1.6e6 (beyond: approximate, in [-1, 1], deterministic).
// Special values as C's; NaN arguments give themselves as above. fma is exact everywhere (a
// hardware instruction or libm's correctly rounded one), so the bits are the same on every machine.
double ownSinD(double x);
double ownCosD(double x);
double ownTanD(double x);
double ownExpD(double x);
double ownLogD(double x);
double ownPowD(double x, double y);
double ownAtan2D(double y, double x);

// The double helpers they share (exposed for the JIT's tests and constants).
namespace own {
// fdlibm (Sun, permissive licence) constants.
inline constexpr double kInvPio2 = 6.36619772367581382433e-01;
inline constexpr double kPio2_1 = 1.57079632673412561417e+00;
inline constexpr double kPio2_2 = 6.07710050630396597660e-11;
inline constexpr double kPio2_3 = 2.02226624871116645580e-21;
inline constexpr double kS[6] = {-1.66666666666666324348e-01, 8.33333333332248946124e-03, -1.98412698298579493134e-04,
                                 2.75573137070700676789e-06,  -2.50507602534068634195e-08, 1.58969099521155010221e-10};
inline constexpr double kC[6] = {4.16666666666666019037e-02,  -1.38888888888741095749e-03, 2.48015872894767294178e-05,
                                 -2.75573143513906633035e-07, 2.08757232129817482790e-09,  -1.13596475577881948265e-11};
inline constexpr double kAtanHi[4] = {4.63647609000806093515e-01, 7.85398163397448278999e-01, 9.82793723247329054082e-01, 1.57079632679489655800e+00};
inline constexpr double kAtanLo[4] = {2.26987774529616870924e-17, 3.06161699786838301793e-17, 1.39033110312309984516e-17, 6.12323399573676603587e-17};
inline constexpr double kAT[11] = {3.33333333333329318027e-01,  -1.99999999998764832476e-01, 1.42857142725034663711e-01,  -1.11111104054623557880e-01,
                                   9.09088713343650656196e-02,  -7.69187620504482999495e-02, 6.66107313738753120669e-02,  -5.83357013379057348645e-02,
                                   4.97687799461593236017e-02,  -3.65315727442169155270e-02, 1.62858201153657823623e-02};
inline constexpr double kPi = 3.14159265358979311600e+00;
inline constexpr double kPio4 = 7.85398163397448278999e-01;
// Tables (exact values from 60-digit arithmetic, rounded once): 2^(j/32); 2^r's Taylor
// coefficients ln2^k / k!; for ln, c_i = 0.75 + i/128 (i = 0..96), invc_i = 1/c_i rounded to 28
// bits (so a float's mantissa times it is exact), logc_i = -ln(invc_i) (c_32 = 1: logc 0).
inline constexpr double kExp2T[32] = {
0x1.0000000000000p+0, 0x1.059b0d3158574p+0, 0x1.0b5586cf9890fp+0, 0x1.11301d0125b51p+0, 0x1.172b83c7d517bp+0, 0x1.1d4873168b9aap+0, 0x1.2387a6e756238p+0, 0x1.29e9df51fdee1p+0, 0x1.306fe0a31b715p+0, 0x1.371a7373aa9cbp+0, 0x1.3dea64c123422p+0, 0x1.44e086061892dp+0, 0x1.4bfdad5362a27p+0, 0x1.5342b569d4f82p+0, 0x1.5ab07dd485429p+0, 0x1.6247eb03a5585p+0, 0x1.6a09e667f3bcdp+0, 0x1.71f75e8ec5f74p+0, 0x1.7a11473eb0187p+0, 0x1.82589994cce13p+0, 0x1.8ace5422aa0dbp+0, 0x1.93737b0cdc5e5p+0, 0x1.9c49182a3f090p+0, 0x1.a5503b23e255dp+0, 0x1.ae89f995ad3adp+0, 0x1.b7f76f2fb5e47p+0, 0x1.c199bdd85529cp+0, 0x1.cb720dcef9069p+0, 0x1.d5818dcfba487p+0, 0x1.dfc97337b9b5fp+0, 0x1.ea4afa2a490dap+0, 0x1.f50765b6e4540p+0};
inline constexpr double kExp2C[4] = {0x1.62e42fefa39efp-1, 0x1.ebfbdff82c58fp-3, 0x1.c6b08d704a0c0p-5, 0x1.3b2ab6fba4e77p-7};
inline constexpr double kLogInvC[97] = {0x1.5555556000000p+0, 0x1.51d07ea000000p+0, 0x1.4e5e0a8000000p+0, 0x1.4afd6a0000000p+0, 0x1.47ae148000000p+0, 0x1.446f866000000p+0, 0x1.4141414000000p+0, 0x1.3e22cbc000000p+0, 0x1.3b13b14000000p+0, 0x1.3813814000000p+0, 0x1.3521cfc000000p+0, 0x1.323e34a000000p+0, 0x1.2f684be000000p+0, 0x1.2c9fb4e000000p+0, 0x1.29e412a000000p+0, 0x1.27350b8000000p+0, 0x1.2492492000000p+0, 0x1.21fb782000000p+0, 0x1.1f7047e000000p+0, 0x1.1cf06ae000000p+0, 0x1.1a7b962000000p+0, 0x1.1811812000000p+0, 0x1.15b1e60000000p+0, 0x1.135c812000000p+0, 0x1.1111112000000p+0, 0x1.0ecf56c000000p+0, 0x1.0c97150000000p+0, 0x1.0a6810a000000p+0, 0x1.0842108000000p+0, 0x1.0624dd2000000p+0, 0x1.0410410000000p+0, 0x1.0204082000000p+0, 0x1.0000000000000p+0, 0x1.fc07f02000000p-1, 0x1.f81f820000000p-1, 0x1.f44659e000000p-1, 0x1.f07c1f0000000p-1, 0x1.ecc07b4000000p-1, 0x1.e9131ac000000p-1, 0x1.e573aca000000p-1, 0x1.e1e1e1e000000p-1, 0x1.de5d6e4000000p-1, 0x1.dae6076000000p-1, 0x1.d77b654000000p-1, 0x1.d41d41e000000p-1, 0x1.d0cb590000000p-1, 0x1.cd8568a000000p-1, 0x1.ca4b306000000p-1, 0x1.c71c71c000000p-1, 0x1.c3f8f02000000p-1, 0x1.c0e0704000000p-1, 0x1.bdd2b8a000000p-1, 0x1.bacf914000000p-1, 0x1.b7d6c3e000000p-1, 0x1.b4e81b4000000p-1, 0x1.b203640000000p-1, 0x1.af286bc000000p-1, 0x1.ac5701a000000p-1, 0x1.a98ef60000000p-1, 0x1.a6d01a6000000p-1, 0x1.a41a41a000000p-1, 0x1.a16d3fa000000p-1, 0x1.9ec8e96000000p-1, 0x1.9c2d14e000000p-1, 0x1.999999a000000p-1, 0x1.970e4f8000000p-1, 0x1.948b0fc000000p-1, 0x1.920fb4a000000p-1, 0x1.8f9c190000000p-1, 0x1.8d3018e000000p-1, 0x1.8acb910000000p-1, 0x1.886e5f0000000p-1, 0x1.8618618000000p-1, 0x1.83c977a000000p-1, 0x1.8181818000000p-1, 0x1.7f405fe000000p-1, 0x1.7d05f42000000p-1, 0x1.7ad2208000000p-1, 0x1.78a4c82000000p-1, 0x1.767dce4000000p-1, 0x1.745d174000000p-1, 0x1.7242880000000p-1, 0x1.702e05c000000p-1, 0x1.6e1f76c000000p-1, 0x1.6c16c16000000p-1, 0x1.6a13cd2000000p-1, 0x1.6816816000000p-1, 0x1.661ec6a000000p-1, 0x1.642c85a000000p-1, 0x1.623fa78000000p-1, 0x1.6058160000000p-1, 0x1.5e75bb8000000p-1, 0x1.5c9882c000000p-1, 0x1.5ac056c000000p-1, 0x1.58ed230000000p-1, 0x1.571ed3c000000p-1, 0x1.5555556000000p-1};
inline constexpr double kLogC[97] = {-0x1.269621334db92p-2, -0x1.1bf9960aa6b95p-2, -0x1.1178e84a7e47cp-2, -0x1.071385f4d5862p-2, -0x1.f991c6eb3b379p-3, -0x1.e530f03c71012p-3, -0x1.d1037f1e55e7bp-3, -0x1.bd087327bd8adp-3, -0x1.a93ed3e8ad9e3p-3, -0x1.95a5ae037017fp-3, -0x1.823c16ad1a3c2p-3, -0x1.6f0128a556abcp-3, -0x1.5bf406dd43db2p-3, -0x1.4913d8693b561p-3, -0x1.365fcb0d59016p-3, -0x1.23d7126c9c202p-3, -0x1.1178e8027e47cp-3, -0x1.fe891461bd565p-4, -0x1.da727670446a2p-4, -0x1.b6ac892ed5b1cp-4, -0x1.9335e6a594988p-4, -0x1.700d3122ac0e1p-4, -0x1.4d31165207eacp-4, -0x1.2aa04b00717a4p-4, -0x1.08598c39e3a06p-4, -0x1.ccb73d0ddb2ccp-5, -0x1.894aa1c9fb343p-5, -0x1.466aec7ade3e9p-5, -0x1.0415d81e74444p-5, -0x1.84924edc8cabdp-6, -0x1.0205648935847p-6, -0x1.01015f388de6dp-7, 0x0.0p+0, 0x1.fe02a69106789p-8, 0x1.fc0a890fc03e4p-7, 0x1.7b91b1155b11bp-6, 0x1.f829b1e783300p-6, 0x1.39e87a97ebd60p-5, 0x1.77458f532dcfcp-5, 0x1.b42dd605971bfp-5, 0x1.f0a30c21162a6p-5, 0x1.16536ee637ae1p-4, 0x1.341d79c5bd1d1p-4, 0x1.51b074546183fp-4, 0x1.6f0d284656b4cp-4, 0x1.8c345d1319b21p-4, 0x1.a926d318ad564p-4, 0x1.c5e5489bbc743p-4, 0x1.e2707722af2e6p-4, 0x1.fec912fbbeabbp-4, 0x1.0d77e7a908e59p-3, 0x1.1b72ad33f67a0p-3, 0x1.29552fb9ff523p-3, 0x1.371fc1f6e8f74p-3, 0x1.44d2b710b7d1ep-3, 0x1.526e5e5a1b438p-3, 0x1.5ff3073a793d4p-3, 0x1.6d60feac9d21dp-3, 0x1.7ab890410d909p-3, 0x1.87fa06910c911p-3, 0x1.9525a9e3456b4p-3, 0x1.a23bc1d52b563p-3, 0x1.af3c949e0bff3p-3, 0x1.bc286789d8cd6p-3, 0x1.c8ff7c59a9a22p-3, 0x1.d5c216b8fbb91p-3, 0x1.e2707726af2e6p-3, 0x1.ef0adcaec5936p-3, 0x1.fb9186b5e3e2bp-3, 0x1.04025929cd041p-2, 0x1.0a324e0f390e3p-2, 0x1.1058bfb6e4ad5p-2, 0x1.1675cacaba60ep-2, 0x1.1c898c34199fbp-2, 0x1.22941fc0f7966p-2, 0x1.2895a113686a3p-2, 0x1.2e8e2b9811d31p-2, 0x1.347dd9cf87d55p-2, 0x1.3a64c53f945eap-2, 0x1.404308716a7e4p-2, 0x1.4618bc31c5ec2p-2, 0x1.4be5f937778a1p-2, 0x1.51aad874df82dp-2, 0x1.5767715355a6cp-2, 0x1.5d1bdc17809cap-2, 0x1.62c82f0d1c795p-2, 0x1.686c8200b14afp-2, 0x1.6e08eab13a1e4p-2, 0x1.739d7f3fbd007p-2, 0x1.792a55cfd47a3p-2, 0x1.7eaf83c82afc3p-2, 0x1.842d1dc7e8b17p-2, 0x1.89a338581425bp-2, 0x1.8f11e844662c8p-2, 0x1.947941da116fbp-2, 0x1.99d958207e08bp-2, 0x1.9f323eabf984cp-2};
inline constexpr double kLn2 = 0x1.62e42fefa39efp-1;
inline constexpr double kInvLn2d = 0x1.71547652b82fep+0;

// exp2's argument range (beyond: 0 or inf once rounded to float).
inline constexpr double kExp2Lo = -160.0, kExp2Hi = 130.0;
inline constexpr double kThird = 1.0 / 3.0;

double exp2Core(double t);  // 2^t, t clamped to [kExp2Lo, kExp2Hi] (NaN: 1)
double logCore(double d);   // ln(d), d >= 0 from a float (0 gives -inf, inf gives inf)
double atanD(double t);     // t >= 0 or inf

// The doubles' constants (from 120-digit arithmetic: scratch generator, values checked against
// fdlibm's where they share them). pi/2 in three 33-bit parts and the rest, so n * part is exact
// for |n| < 2^20.
inline constexpr double kDPio2_1 = 0x1.921fb54400000p+0, kDPio2_2 = 0x1.0b4611a600000p-34, kDPio2_3 = 0x1.3198a2e000000p-69,
                        kDPio2_3t = 0x1.b839a252049c1p-104;
inline constexpr double kDPiLo = 0x1.1a62633145c07p-53;  // pi - kPi
// ln 2 with 42 bits (k * hi exact) and the rest; ln2 / 32 with 36 bits and the rest; 32 / ln 2.
inline constexpr double kDLn2Hi = 0x1.62e42fefa3800p-1, kDLn2Lo = 0x1.ef35793c76730p-45;
inline constexpr double kDLn2_32Hi = 0x1.62e42fefa0000p-6, kDLn2_32Lo = 0x1.cf79abc9e3b3ap-45, kDInvLn2_32 = 0x1.71547652b82fep+5;
inline constexpr double kDExpLo = -746.0, kDExpHi = 710.0;  // exp's argument clamp (0 / inf beyond)
// 2^(j/32) as hi + lo; for ln, c_i = 0.75 + i/128, invc_i = 1/c_i rounded, -ln(invc_i) as hi + lo.
inline constexpr double kDExpTH[32] = {0x1.0000000000000p+0, 0x1.059b0d3158574p+0, 0x1.0b5586cf9890fp+0, 0x1.11301d0125b51p+0, 0x1.172b83c7d517bp+0, 0x1.1d4873168b9aap+0, 0x1.2387a6e756238p+0, 0x1.29e9df51fdee1p+0, 0x1.306fe0a31b715p+0, 0x1.371a7373aa9cbp+0, 0x1.3dea64c123422p+0, 0x1.44e086061892dp+0, 0x1.4bfdad5362a27p+0, 0x1.5342b569d4f82p+0, 0x1.5ab07dd485429p+0, 0x1.6247eb03a5585p+0, 0x1.6a09e667f3bcdp+0, 0x1.71f75e8ec5f74p+0, 0x1.7a11473eb0187p+0, 0x1.82589994cce13p+0, 0x1.8ace5422aa0dbp+0, 0x1.93737b0cdc5e5p+0, 0x1.9c49182a3f090p+0, 0x1.a5503b23e255dp+0, 0x1.ae89f995ad3adp+0, 0x1.b7f76f2fb5e47p+0, 0x1.c199bdd85529cp+0, 0x1.cb720dcef9069p+0, 0x1.d5818dcfba487p+0, 0x1.dfc97337b9b5fp+0, 0x1.ea4afa2a490dap+0, 0x1.f50765b6e4540p+0};
inline constexpr double kDExpTL[32] = {0x0.0p+0, 0x1.d73e2a475b465p-55, 0x1.8a62e4adc610bp-54, -0x1.6c51039449b3ap-54, -0x1.19041b9d78a76p-55, 0x1.e016e00a2643cp-54, 0x1.9b07eb6c70573p-54, 0x1.612e8afad1255p-55, 0x1.6f46ad23182e4p-55, -0x1.63aeabf42eae2p-54, 0x1.ada0911f09ebcp-55, 0x1.89b7a04ef80d0p-59, 0x1.d4397afec42e2p-56, -0x1.07abe1db13cadp-55, 0x1.6324c054647adp-54, -0x1.383c17e40b497p-54, -0x1.bdd3413b26456p-54, -0x1.16e4786887a99p-55, -0x1.41577ee04992fp-55, -0x1.d4c1dd41532d8p-54, 0x1.6e9f156864b27p-54, -0x1.75fc781b57ebcp-57, 0x1.c7c46b071f2bep-56, -0x1.d2f6edb8d41e1p-54, 0x1.7a1cd345dcc81p-54, -0x1.5584f7e54ac3bp-56, 0x1.11065895048ddp-55, 0x1.503cbd1e949dbp-56, 0x1.2ed02d75b3707p-55, -0x1.1a5cd4f184b5cp-54, -0x1.e9c23179c2893p-54, 0x1.9d3e12dd8a18bp-54};
inline constexpr double kDLogInvC[97] = {0x1.5555555555555p+0, 0x1.51d07eae2f815p+0, 0x1.4e5e0a72f0539p+0, 0x1.4afd6a052bf5bp+0, 0x1.47ae147ae147bp+0, 0x1.446f86562d9fbp+0, 0x1.4141414141414p+0, 0x1.3e22cbce4a902p+0, 0x1.3b13b13b13b14p+0, 0x1.3813813813814p+0, 0x1.3521cfb2b78c1p+0, 0x1.323e34a2b10bfp+0, 0x1.2f684bda12f68p+0, 0x1.2c9fb4d812ca0p+0, 0x1.29e4129e4129ep+0, 0x1.27350b8812735p+0, 0x1.2492492492492p+0, 0x1.21fb78121fb78p+0, 0x1.1f7047dc11f70p+0, 0x1.1cf06ada2811dp+0, 0x1.1a7b9611a7b96p+0, 0x1.1811811811812p+0, 0x1.15b1e5f75270dp+0, 0x1.135c81135c811p+0, 0x1.1111111111111p+0, 0x1.0ecf56be69c90p+0, 0x1.0c9714fbcda3bp+0, 0x1.0a6810a6810a7p+0, 0x1.0842108421084p+0, 0x1.0624dd2f1a9fcp+0, 0x1.0410410410410p+0, 0x1.0204081020408p+0, 0x1.0000000000000p+0, 0x1.fc07f01fc07f0p-1, 0x1.f81f81f81f820p-1, 0x1.f44659e4a4271p-1, 0x1.f07c1f07c1f08p-1, 0x1.ecc07b301ecc0p-1, 0x1.e9131abf0b767p-1, 0x1.e573ac901e574p-1, 0x1.e1e1e1e1e1e1ep-1, 0x1.de5d6e3f8868ap-1, 0x1.dae6076b981dbp-1, 0x1.d77b654b82c34p-1, 0x1.d41d41d41d41dp-1, 0x1.d0cb58f6ec074p-1, 0x1.cd85689039b0bp-1, 0x1.ca4b3055ee191p-1, 0x1.c71c71c71c71cp-1, 0x1.c3f8f01c3f8f0p-1, 0x1.c0e070381c0e0p-1, 0x1.bdd2b899406f7p-1, 0x1.bacf914c1bad0p-1, 0x1.b7d6c3dda338bp-1, 0x1.b4e81b4e81b4fp-1, 0x1.b2036406c80d9p-1, 0x1.af286bca1af28p-1, 0x1.ac5701ac5701bp-1, 0x1.a98ef606a63bep-1, 0x1.a6d01a6d01a6dp-1, 0x1.a41a41a41a41ap-1, 0x1.a16d3f97a4b02p-1, 0x1.9ec8e951033d9p-1, 0x1.9c2d14ee4a102p-1, 0x1.999999999999ap-1, 0x1.970e4f80cb872p-1, 0x1.948b0fcd6e9e0p-1, 0x1.920fb49d0e229p-1, 0x1.8f9c18f9c18fap-1, 0x1.8d3018d3018d3p-1, 0x1.8acb90f6bf3aap-1, 0x1.886e5f0abb04ap-1, 0x1.8618618618618p-1, 0x1.83c977ab2beddp-1, 0x1.8181818181818p-1, 0x1.7f405fd017f40p-1, 0x1.7d05f417d05f4p-1, 0x1.7ad2208e0ecc3p-1, 0x1.78a4c8178a4c8p-1, 0x1.767dce434a9b1p-1, 0x1.745d1745d1746p-1, 0x1.724287f46debcp-1, 0x1.702e05c0b8170p-1, 0x1.6e1f76b4337c7p-1, 0x1.6c16c16c16c17p-1, 0x1.6a13cd1537290p-1, 0x1.6816816816817p-1, 0x1.661ec6a5122f9p-1, 0x1.642c8590b2164p-1, 0x1.623fa77016240p-1, 0x1.6058160581606p-1, 0x1.5e75bb8d015e7p-1, 0x1.5c9882b931057p-1, 0x1.5ac056b015ac0p-1, 0x1.58ed2308158edp-1, 0x1.571ed3c506b3ap-1, 0x1.5555555555555p-1};
inline constexpr double kDLogCH[97] = {-0x1.269621134db91p-2, -0x1.1bf99635a6b95p-2, -0x1.1178e8227e47ap-2, -0x1.07138604d5864p-2, -0x1.f991c6cb3b37ap-3, -0x1.e530effe71013p-3, -0x1.d1037f2655e7bp-3, -0x1.bd087383bd8aap-3, -0x1.a93ed3c8ad9e5p-3, -0x1.95a5adcf70182p-3, -0x1.823c16551a3c0p-3, -0x1.6f0128b756ab9p-3, -0x1.5bf406b543db0p-3, -0x1.4913d8333b563p-3, -0x1.365fcb0159014p-3, -0x1.23d712a49c201p-3, -0x1.1178e8227e47ap-3, -0x1.fe89139dbd565p-4, -0x1.da7276384469ep-4, -0x1.b6ac88dad5b1dp-4, -0x1.9335e5d594988p-4, -0x1.700d30aeac0e8p-4, -0x1.4d3115d207eacp-4, -0x1.2aa04a44717a1p-4, -0x1.08598b59e3a06p-4, -0x1.ccb73cdddb2d0p-5, -0x1.894aa149fb34bp-5, -0x1.466aed42de3f9p-5, -0x1.0415d89e74440p-5, -0x1.8492528c8cac5p-6, -0x1.0205658935837p-6, -0x1.010157588de69p-7, 0x0.0p+0, 0x1.fe02a6b106799p-8, 0x1.fc0a8b0fc03c4p-7, 0x1.7b91b07d5b126p-6, 0x1.f829b0e7832f8p-6, 0x1.39e87b9febd68p-5, 0x1.77458f632dcffp-5, 0x1.b42dd711971b9p-5, 0x1.f0a30c01162a8p-5, 0x1.16536eea37ae3p-4, 0x1.341d7961bd1d0p-4, 0x1.51b073f06183cp-4, 0x1.6f0d28ae56b4ep-4, 0x1.8c345d6319b23p-4, 0x1.a926d3a4ad562p-4, 0x1.c5e548f5bc743p-4, 0x1.e27076e2af2eap-4, 0x1.fec9131dbeabcp-4, 0x1.0d77e7cd08e5bp-3, 0x1.1b72ad52f67a2p-3, 0x1.29552f81ff521p-3, 0x1.371fc201e8f75p-3, 0x1.44d2b6ccb7d1cp-3, 0x1.526e5e3a1b438p-3, 0x1.5ff3070a793d6p-3, 0x1.6d60fe719d21bp-3, 0x1.7ab890210d907p-3, 0x1.87fa06520c911p-3, 0x1.9525a9cf456b6p-3, 0x1.a23bc1fe2b561p-3, 0x1.af3c94e80bff3p-3, 0x1.bc286742d8cd4p-3, 0x1.c8ff7c79a9a20p-3, 0x1.d5c216b4fbb94p-3, 0x1.e27076e2af2e8p-3, 0x1.ef0adcbdc5935p-3, 0x1.fb9186d5e3e29p-3, 0x1.0402594b4d041p-2, 0x1.0a324e27390e2p-2, 0x1.1058bf9ae4ad4p-2, 0x1.1675cababa60fp-2, 0x1.1c898c16999fbp-2, 0x1.22941fbcf7966p-2, 0x1.2895a13de86a4p-2, 0x1.2e8e2bae11d31p-2, 0x1.347dd9a987d56p-2, 0x1.3a64c556945eap-2, 0x1.404308686a7e4p-2, 0x1.4618bc21c5ec2p-2, 0x1.4be5f957778a1p-2, 0x1.51aad872df82ep-2, 0x1.5767717455a6cp-2, 0x1.5d1bdbf5809cap-2, 0x1.62c82f2b9c796p-2, 0x1.686c81e9b14adp-2, 0x1.6e08eaa2ba1e4p-2, 0x1.739d7f6bbd007p-2, 0x1.792a55fdd47a1p-2, 0x1.7eaf83b82afc2p-2, 0x1.842d1da1e8b18p-2, 0x1.89a3386c1425bp-2, 0x1.8f11e873662c8p-2, 0x1.947941c2116fbp-2, 0x1.99d958117e08ap-2, 0x1.9f323ecbf984dp-2};
inline constexpr double kDLogCL[97] = {-0x1.e0efadd9db02ap-56, 0x1.e9575c2124912p-56, -0x1.b8ce2d07f1cb7p-56, 0x1.24e912b16ec8bp-60, -0x1.ecca0cdf30143p-58, 0x1.f7627ef82f3f0p-57, 0x1.3f3adb7b71cbcp-58, 0x1.1165504ad749ep-59, -0x1.bcafa9de97202p-57, -0x1.8a16283fdbd1cp-57, -0x1.6dcd318f4187ep-57, 0x1.37967087859b9p-59, 0x1.1f5b44c0df7f7p-61, 0x1.0d5604930f137p-58, -0x1.bea08d2dca256p-57, -0x1.51c7e9efae297p-57, 0x1.0e63a5f01c693p-58, 0x1.ac9f4215f9394p-58, -0x1.401fa71733017p-58, 0x1.002bf768e52d0p-58, 0x1.478a85704ccb7p-58, -0x1.a36a677b4c8b2p-59, -0x1.da7d0b1e10b2fp-60, -0x1.aea2c72d05c08p-58, 0x1.dd7009902bf32p-58, 0x1.e48fb0500efd5p-59, 0x1.2ba0b44cfaee5p-59, 0x1.9badefe942718p-60, -0x1.c05cf1d753621p-59, 0x1.d192d0619fa68p-60, -0x1.27c8e8416e717p-60, -0x1.46662d417cecep-62, 0x0.0p+0, -0x1.e44b7e3711e7fp-67, -0x1.83092c5964281p-62, -0x1.6d80ab38e9430p-62, 0x1.33e3f04f1ef25p-60, -0x1.5bfa937f551b7p-59, 0x1.8d3ca87b92968p-63, 0x1.0a34531f67db5p-59, 0x1.85f325c5bbacdp-59, 0x1.2189705cf74cap-58, -0x1.3599f227becbbp-58, -0x1.5b61c65e5741ap-58, -0x1.20db323097324p-59, -0x1.294d2f5668495p-58, -0x1.d7a16eab1e2adp-59, 0x1.2eb0bf7c0b0d9p-59, -0x1.61578001e015ap-60, -0x1.5746b9981b36cp-58, 0x1.9a5dc5e9030adp-57, -0x1.fbe7ee5c69946p-57, 0x1.301771c407dc0p-57, 0x1.e6cb62af18a02p-62, 0x1.7d3d950f87e23p-59, -0x1.546ff8a470d3ap-57, -0x1.bc60efafc6f6cp-58, 0x1.d551d97132e87p-57, -0x1.1072534a57e7dp-57, -0x1.9f7fdbfa08d9ap-57, -0x1.26fb3e2b1d1dap-57, 0x1.24dc46c1ea664p-57, 0x1.a3398064df33ep-57, 0x1.cfce744870f57p-58, -0x1.4f689f8434011p-57, -0x1.a37794d03657dp-58, -0x1.61578001e015ep-59, 0x1.e8637950dc20dp-57, 0x1.355519b0de535p-57, -0x1.08ec217a5022dp-57, 0x1.bdcfde8061c03p-56, 0x1.3f415699663ecp-63, 0x1.ce63eab883727p-61, 0x1.9f1a39d500e3cp-56, -0x1.dbd7ac258a2bdp-58, 0x1.7ad24c13f040fp-56, -0x1.1e99b72bd7bf2p-57, -0x1.16ea62c048cfbp-56, 0x1.cbcd735d03424p-60, -0x1.f79f6c1059cdbp-57, -0x1.7a42642661c62p-61, -0x1.4b366b609027ap-58, -0x1.d8db0a7cc1543p-56, -0x1.fb2a49af933e8p-57, -0x1.7dc9c7c23801fp-56, -0x1.090a0dd59fe35p-58, 0x1.710af840538e3p-56, -0x1.bfb1b39ca3a0fp-56, 0x1.ce24c53fad3f0p-58, 0x1.f057691fe9ed7p-56, -0x1.698b43096b576p-59, 0x1.54ec519784677p-56, 0x1.2d38c40881e0bp-57, 0x1.f85da755a61a3p-56, 0x1.1266e8a3e8838p-57, -0x1.315b444ee1f38p-56, -0x1.a92e513217f58p-59};

struct DD {
    double hi, lo;
};
DD logDD(double d);                // ln(d) as hi + lo, d > 0 finite (subnormals too)
double expDD(double hi, double lo);  // e^(hi + lo), hi not NaN (clamped to [kDExpLo, kDExpHi])
}  // namespace own

}  // namespace tc::expr
