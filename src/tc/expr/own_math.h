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
// two, the first NaN of x then y), other NaN results the canonical quiet NaN. Double arguments still
// go to libm.
namespace tc::expr {

float ownSinF(float x);
float ownCosF(float x);
float ownTanF(float x);
float ownExpF(float x);
float ownLogF(float x);
float ownPowF(float x, float y);
float ownAtan2F(float y, float x);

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
}  // namespace own

}  // namespace tc::expr
