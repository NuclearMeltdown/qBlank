#include "render/video_renderer.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "i18n.h"
#include "render/display.h"
#include "render/fsr1_constants.h"
#include "render/shared_frames.h"
namespace cap {

namespace {

// Rec.601 / Rec.709 conversion coefficients: Cr->R, Cb->G, Cr->G, Cb->B.
void MatrixCoefficients(ColorMatrix matrix, bool hd, float out[4]) {
  const bool use709 = (matrix == ColorMatrix::BT709) || (matrix == ColorMatrix::Auto && hd);
  if (use709) {
    out[0] = 1.5748f;
    out[1] = 0.187324f;
    out[2] = 0.468124f;
    out[3] = 1.8556f;
  } else {
    out[0] = 1.402f;
    out[1] = 0.344136f;
    out[2] = 0.714136f;
    out[3] = 1.772f;
  }
}

}  // namespace

VideoRenderer::VideoRenderer() : passes_(CreateRenderPasses(GraphicsApi::D3D11)) {}

VideoRenderer::~VideoRenderer() {
  Shutdown();
}

// ------------------------------------------------------------------ lifetime

bool VideoRenderer::Initialize(Display* display, std::string* error) {
  display_ = display;
  // The passes have to draw with the display's backend. Made again only when
  // that is not the one the constructor assumed.
  if (display && (!passes_ || passes_->api() != display->api())) {
    std::unique_ptr<RenderPasses> passes = CreateRenderPasses(display->api());
    if (!passes) {
      return ReportError(error, CAP_SAID(std::string(T("Keine Render-Passes für ",
                                                       "No render passes for ")) +
                                         GraphicsApiName(display->api())));
    }
    if (passes_) passes_->Shutdown();
    passes_ = std::move(passes);
  }
  return passes_->Initialize(display, error);
}

void VideoRenderer::Shutdown() {
  for (int s = 0; s < kYuvStreams; ++s) ReleaseYuv((Yuv)s);
  ReleaseSourceTextures();
  // The passes close their side in Shutdown.
  sourceFrames_.reset();
  passes_->Shutdown();
  display_ = nullptr;
}

bool VideoRenderer::AttachSourceFrames(const std::shared_ptr<SharedFrames>& frames) {
  if (frames == sourceFrames_) return true;
  ReleaseSourceTextures();
  sourceFrames_.reset();
  const bool ok = passes_->AttachSourceFrames(frames);
  if (ok) sourceFrames_ = frames;
  if (source_.valid()) CreateSourceTextures(nullptr);
  return ok;
}

// ------------------------------------------------------------- source format

void VideoRenderer::ReleaseSourceTextures() {
  passes_->ReleasePlanes();
  planeCount_ = 0;
  historyWrite_ = 0;
  historyCount_ = 0;
  hasFrame_ = false;
}

bool VideoRenderer::SetSourceFormat(const VideoFormatInfo& info, std::string* error) {
  // A frame still waiting for its analyses was laid out in the old format.
  analysisPending_ = false;
  if (!info.valid()) {
    ReleaseSourceTextures();
    source_ = VideoFormatInfo{};
    return false;
  }
  const bool same = source_.width == info.width && source_.height == info.height &&
                    source_.subtypeLabel == info.subtypeLabel;
  source_ = info;
  if (same && planeCount_ > 0) return true;

  // New format means a new measurement. The verdicts themselves should not
  // change -- the source decides its levels and its field structure, not the
  // pixel format we asked for -- but the evidence has to be gathered from the
  // new byte layout. The same format without textures is the graphics started
  // again after a lost device; what was measured still holds.
  if (!same) ResetAnalysis();

  ReleaseSourceTextures();

  switch (info.layout) {
    case PixelLayout::Yuyv:
      kind_ = FormatKind::Yuy2;
      break;
    case PixelLayout::Uyvy:
      kind_ = FormatKind::Uyvy;
      break;
    case PixelLayout::Yvyu:
      kind_ = FormatKind::Yvyu;
      break;
    case PixelLayout::Nv12:
      kind_ = FormatKind::Nv12;
      break;
    case PixelLayout::P010:
    case PixelLayout::P016:
      kind_ = FormatKind::P010;
      // P010 parks ten bits at the top of each sixteen, so a full scale sample
      // reads back as 65472/65535 rather than 1. P016 uses all sixteen.
      tenBitContainer_ = (info.layout == PixelLayout::P010);
      break;
    case PixelLayout::I420:
    case PixelLayout::Yv12:
      kind_ = FormatKind::Planar420;
      planarUvSwapped_ = (info.layout == PixelLayout::Yv12);  // YV12 stores V first
      break;
    default:
      kind_ = FormatKind::Rgb;
      break;
  }

  return CreateSourceTextures(error);
}

bool VideoRenderer::CreateSourceTextures(std::string* error) {
  const int w = source_.width;
  const int h = source_.height;

  auto makePlane = [&](int index, int pw, int ph, PlaneFormat fmt) -> bool {
    return passes_->CreatePlane(index, pw, ph, fmt);
  };

  bool ok = true;
  switch (kind_) {
    case FormatKind::Yuy2:
    case FormatKind::Uyvy:
    case FormatKind::Yvyu:
      // Two pixels per RGBA texel.
      ok = makePlane(0, (w + 1) / 2, h, PlaneFormat::Rgba8);
      planeCount_ = 1;
      break;
    case FormatKind::Nv12:
      ok = makePlane(0, w, h, PlaneFormat::R8) &&
           makePlane(1, (w + 1) / 2, (h + 1) / 2, PlaneFormat::Rg8);
      planeCount_ = 2;
      break;
    case FormatKind::P010:
      ok = makePlane(0, w, h, PlaneFormat::R16) &&
           makePlane(1, (w + 1) / 2, (h + 1) / 2, PlaneFormat::Rg16);
      planeCount_ = 2;
      break;
    case FormatKind::Planar420:
      ok = makePlane(0, w, h, PlaneFormat::R8) &&
           makePlane(1, (w + 1) / 2, (h + 1) / 2, PlaneFormat::R8) &&
           makePlane(2, (w + 1) / 2, (h + 1) / 2, PlaneFormat::R8);
      planeCount_ = 3;
      break;
    case FormatKind::Rgb:
    default:
      // BGRA for both: RGB32 goes in as it is, RGB24 gains its alpha on upload.
      // An HDR screen's half floats stay what they are.
      ok = makePlane(0, w, h,
                     source_.layout == PixelLayout::Rgba16F ? PlaneFormat::Rgba16F
                                                            : PlaneFormat::Bgra8);
      planeCount_ = 1;
      break;
  }

  if (!ok) {
    ReleaseSourceTextures();
    ReportError(error, CAP_SAID(T("Videotexturen konnten nicht angelegt werden",
                                     "The video textures could not be created")));
    return false;
  }
  CAP_LOG("Source textures created: %s %dx%d (%d planes)", source_.subtypeLabel.c_str(), w, h,
          planeCount_);
  return true;
}

bool VideoRenderer::EnsureIntermediate(int width, int height) {
  // Eight bits cannot hold linear light: an HDR highlight is a value above one,
  // and this is the buffer it would be thrown away in -- before the tone mapping
  // at the end of the pipeline ever got to look at it. So the picture between
  // the passes is half float whenever the source is HDR, and stays eight bit
  // otherwise, where it costs nothing and is all that is needed.
  return passes_->EnsureIntermediate(width, height, hdrTransfer_ != Transfer::Sdr);
}

// The picture as an ordinary screen would see it, whatever the screen is
// actually doing. Recording, screenshots and the virtual camera are all eight
// bit and all want the same thing: the tone mapped picture. Reading back the
// buffer between the passes would hand them linear light, and reading back what
// went to the display would hand them scRGB when the display is HDR -- neither
// is a picture anything else can use.
//
// It reuses the scaling shader at one to one with nearest sampling, because
// that shader already knows how to turn linear light into an ordinary picture
// and there is no reason to have two copies of that curve.
std::unique_ptr<StillCopy> VideoRenderer::CopyStillHalf() {
  if (!passes_->hasIntermediate() || !display_ || hdrTransfer_ == Transfer::Sdr) return nullptr;
  if (!passes_->intermediateWide()) return nullptr;

  // Square pixels here too, and in linear light so nothing about the range is
  // decided on the way. A still is allowed the extra pass; it happens when
  // somebody presses a key, not sixty times a second.
  PassImage from = PassImage::Intermediate;
  int fromW = passes_->intermediateWidth();
  int fromH = passes_->intermediateHeight();
  if (deliveryHalfNeeded()) {
    if (!RenderDelivery(PassImage::DeliveryHalf)) return nullptr;
    from = PassImage::DeliveryHalf;
    fromW = deliveryWidth_;
    fromH = deliveryHeight_;
  }
  return passes_->CopyStill(from, fromW, fromH);
}

// The picture on its way out of the window's world. Two jobs in one pass,
// either of which can be the only reason it runs: resample to square pixels,
// and -- when the source is HDR and the destination is not -- lay the tone
// curve over it. It reuses the scaling shader because that shader already
// knows both, and there is no reason to keep a second copy of either.
//
// The recording at its own, smaller size is a third job of the same pass,
// into its own target: the camera and the stills keep the full picture.
bool VideoRenderer::RenderDelivery(PassImage target) {
  if (!passes_->hasIntermediate() || !display_) return false;
  const bool own = RecordImage(target);
  const int width = own ? recordWidth_ : deliveryWidth_;
  const int height = own ? recordHeight_ : deliveryHeight_;
  if (width <= 0 || height <= 0) return false;
  const bool half = HalfImage(target);
  const bool easuResize = !own && deliveryResize() &&
                          (deliveryFilter_ == (int)ScaleFilter::FsrEasu ||
                           deliveryFilter_ == (int)ScaleFilter::FsrEasuRcas);
  const bool rcas = easuResize && deliveryFilter_ == (int)ScaleFilter::FsrEasuRcas &&
                    deliverySharpen_ > 0.0f;

  ScaleParams sc = {};
  sc.srcSize[0] = (float)passes_->intermediateWidth();
  sc.srcSize[1] = (float)passes_->intermediateHeight();
  sc.dstSize[0] = (float)width;
  sc.dstSize[1] = (float)height;
  if (easuResize) {
    PopulateFsrEasuConstants(sc.srcSize[0], sc.srcSize[1], sc.dstSize[0], sc.dstSize[1],
                             sc.easuCon);
  }
  // At one to one nearest is exact, and it is the only filter that cannot
  // invent anything. When the size does change, the picture gets the same
  // filter the window would have used -- that is the whole point of the
  // setting reaching this far. Shrinking for the recording takes a tent as
  // wide as the shrink: the window's filters look at four pixels, and from
  // 1440 lines to 720 that would skip half of them and alias.
  const int deliveryFilter = deliveryFilter_ == (int)ScaleFilter::FsrEasuRcas
                                 ? (int)ScaleFilter::FsrEasu
                                 : deliveryFilter_;
  sc.filter = own ? kShrinkFilter : deliveryResize() ? deliveryFilter : 0;
  // All of these belong to the display rather than to the picture. Scanlines
  // and the mask especially: they are drawn for a particular size on a
  // particular screen, and baking them into a file would put the gaps in the
  // wrong places for whoever plays it back.
  sc.sharpen = 0.0f;
  sc.scanlines = 0.0f;
  sc.mask = 0;
  sc.maskStrength = 0.0f;
  sc.nativeSpan = 0.0f;
  sc.linePitch = 0.0f;
  sc.transfer = (int32_t)hdrTransfer_;
  sc.outputHdr = 0;   // this copy is for things that are not a screen
  sc.paperWhite = paperWhiteNits_;
  sc.sourcePeak = sourcePeakNits_;
  sc.displayPeak = 100.0f;  // an ordinary screen, by definition of what this is for
  // The half float target is the one case here that is not headed for an
  // ordinary screen: it carries linear light on to either a PQ recording or a
  // wide screenshot, and tone mapping it down to a hundred nits first would
  // throw away precisely what those exist for. It only ever resamples.
  //
  // The eight bit target skips the same block whenever there is no HDR to map:
  // an SDR picture is already display encoded, the transfer step would be a
  // pair of inverse curves cancelling out, and the clamp is the only thing left
  // in there -- which is exactly what the resample must not need.
  sc.passthrough = (half || hdrTransfer_ == Transfer::Sdr) ? 1 : 0;

  // The one setting in this pass the user chose rather than the pass deciding
  // for itself. Off, the picture leaves exactly as the window's own scaling
  // found it -- which is the default, because a recording that clipped its
  // highlights cannot be graded back and a clean one can always be graded
  // forward.
  sc.procAmp = (deliveryProcAmp_ && procAmpActive()) ? 1 : 0;
  sc.brightness = deliveryBrightness_;
  sc.contrast = deliveryContrast_;
  sc.saturation = deliverySaturation_;
  sc.hue = deliveryHue_;
  sc.compareSplit = compareSplit_;
  sc.compareAxis = compareAxis_;
  sc.rotation = rotation_;

  if (!rcas) return passes_->Deliver(target, width, height, sc);

  ScaleParams easu = sc;
  easu.filter = (int32_t)ScaleFilter::FsrEasu;
  easu.passthrough = 1;
  easu.procAmp = 0;
  easu.compareSplit = -1.0f;
  const PassImage scratch = PassImage::FsrScratchHalf;
  if (!passes_->Deliver(scratch, width, height, easu)) return passes_->Deliver(target, width, height, sc);

  const ScaleParams easuFallback = sc;
  sc.srcSize[0] = sc.dstSize[0];
  sc.srcSize[1] = sc.dstSize[1];
  sc.filter = kRcasFilter;
  sc.sharpen = 0.0f;
  PopulateFsrRcasConstants(deliverySharpen_, sc.rcasCon);
  if (passes_->DeliverRcas(scratch, target, width, height, sc)) return true;
  return passes_->Deliver(target, width, height, easuFallback);
}

// ----------------------------------------------------------------- uploading

// How often a frame is looked at, and how many frames of evidence are wanted
// before the verdict is frozen. Every third frame for 40 frames is about two
// seconds at 60 Hz -- long enough to see some dark content, short enough that
// the picture has settled before anyone reaches for the settings.
static const int kRangeSampleEvery = 3;
static const int kRangeFramesWanted = 40;
// Luma values per analysed frame. Sparse on purpose: this runs on the render
// thread and must not show up in the frame time.
static const int kRangeSamplesPerFrame = 8192;

void VideoRenderer::AnalyzeLevels(const FrameView& frame) {
  if (rangeVerdict_ != RangeVerdict::Pending) return;
  if (++rangeFramesSeen_ % kRangeSampleEvery != 0) return;

  const int w = source_.width;
  const int h = source_.height;
  if (w < 32 || h < 32) return;

  // Where the brightness lives -- the same answer the rest of the file gets.
  // This had a switch of its own until 3.6.1, and it had drifted: RGB was read
  // byte by byte instead of green only, so in RGB32 every fourth sample was the
  // padding byte. That byte is zero, which put a quarter of the evidence in the
  // "below 16" column before the signal was looked at.
  size_t offset = 0;
  size_t step = 1;
  if (!LumaLayout(&offset, &step)) return;
  const size_t pitch = (size_t)w * step;
  if (pitch * (size_t)h > frame.size) return;

  // And blanking is not picture. Everything outside the active line digitises
  // below black -- on a PEXHDCAP60L it pins to exactly 0 in RGB and 1 in Y, 1.2
  // million samples without one outlier -- and it is an eighth of the frame.
  // Measured along with the picture it drowns the question the measurement is
  // asking: the same capture reads 13.1 % below 16 taken whole and 0.22 % taken
  // inside the picture, against a threshold of 0.2 %. The border was deciding
  // the verdict, on every signal, in the same direction.
  //
  // The content bounds are the right place to stop, and they are ready in time:
  // five windows of nine frames is 45, and no verdict is due before 120. Until
  // they are, a sixteenth off each side, which clears the 22 and 26 point border
  // this card leaves without needing to know anything about it.
  int x0 = w / 16, x1 = w - w / 16;
  int y0 = h / 16, y1 = h - h / 16;
  int bl = 0, bt = 0, br = 0, bb = 0;
  if (contentBounds(&bl, &bt, &br, &bb)) {
    // They are stored top-down and indexed here in buffer order, so for the
    // bottom-up layouts the two vertical edges swap back. The flip is its own
    // inverse.
    if (source_.bottomUp) {
      const int t = h - 1 - bb;
      bb = h - 1 - bt;
      bt = t;
    }
    x0 = bl; x1 = br + 1; y0 = bt; y1 = bb + 1;
  }
  if (x1 - x0 < 32 || y1 - y0 < 32) {
    x0 = 0; x1 = w; y0 = 0; y1 = h;
  }

  // A prime stride so the samples do not land on the same column every row,
  // which on a UI heavy picture would read one vertical stripe and call it the
  // whole frame.
  size_t stride = (size_t)(x1 - x0) * (size_t)(y1 - y0) / (size_t)kRangeSamplesPerFrame;
  if (stride < 1) stride = 1;
  if (stride % 2 == 0) ++stride;

  for (int y = y0; y < y1; ++y) {
    const uint8_t* row = frame.data + offset + (size_t)y * pitch;
    for (int x = x0 + (int)((size_t)y % stride); x < x1; x += (int)stride) {
      const int v = row[(size_t)x * step];
      if (v < rangeMin_) rangeMin_ = v;
      if (v > rangeMax_) rangeMax_ = v;
      if (v < 16) ++rangeBelow16_;
      else if (v > 235) ++rangeAbove235_;
      ++rangeSamples_;
    }
  }

  const int analysed = rangeFramesSeen_ / kRangeSampleEvery;
  if (analysed < kRangeFramesWanted || rangeSamples_ == 0) return;

  // Two ways the sample can be worthless. Without any dark pixels there is
  // nothing to tell the two apart: limited range piles its blacks up at exactly
  // 16, full range goes below it. And a picture with no contrast at all -- a
  // console asleep, a card between signals -- is entirely black, which reads as
  // 100 % below 16 and would otherwise be written down as a confident verdict of
  // full range on no evidence at all.
  //
  // In both cases the evidence is discarded and the measurement starts over, so
  // that whatever appears later is judged on its own. Until something decides,
  // Draw falls back to the rule of thumb for the pixel format.
  if (rangeMin_ > 40 || (rangeMax_ - rangeMin_) < 64) {
    rangeFramesSeen_ = 0;
    rangeSamples_ = 0;
    rangeBelow16_ = 0;
    rangeAbove235_ = 0;
    rangeMin_ = 255;
    rangeMax_ = 0;
    return;
  }

  const double below = (double)rangeBelow16_ / (double)rangeSamples_;
  // The black end decides. Values above 235 are not proof of anything: limited
  // range signals are allowed to carry superwhites, and plenty of sources do.
  rangeVerdict_ = below > 0.002 ? RangeVerdict::Full : RangeVerdict::Limited;
  CAP_LOG(
      "Signal range detected: %s (min %d, max %d, %.3f %% below 16, %llu samples from x %d..%d, y "
      "%d..%d)",
      rangeVerdict_ == RangeVerdict::Full ? "full 0-255" : "limited 16-235", rangeMin_, rangeMax_,
      below * 100.0, (unsigned long long)rangeSamples_, x0, x1 - 1, y0, y1 - 1);
}

// Two questions, asked of the same samples.
//
// First: do the two rows of a pair hold the same picture line? A 240p or 288p
// console packed into a 480 or 576 line frame arrives that way -- the card takes
// two consecutive progressive pictures and interleaves them, so row 2k and row
// 2k+1 are the same line of the picture at two different moments. On everything
// that is standing still they are identical, which is what this measures, and on
// anything that moves they comb, which is why such a source still needs
// deinterlacing. What it does not need is the half line offset a real interlaced
// signal has: applying that is what makes bob step the whole picture down a line
// on every second field.
//
// The test needs nothing to be moving, which is what makes it worth doing first.
//
// Second, only if the answer to the first is no: is there combing? A woven frame
// of a moving picture has lines that sit outside the range their neighbours
// span. That does need motion, which is why the verdict is never frozen on
// "progressive" -- see the header.
static const int kCombSampleEvery = 3;
// Sixty frames of source: a second at 60 Hz, two and a half at 25.
static const int kCombFramesWanted = 20;
// Fraction of a frame's samples that have to comb for that frame to count.
// Genuine interlacing scores in the high single digits to well over ten per
// cent; a still progressive picture scores around a tenth of one. The gap is
// wide, so the threshold sits well clear of both.
static const double kCombThreshold = 0.030;
// And this many frames in the window have to reach it. One is a noise spike;
// two is something that was moving.
static const int kCombFramesNeeded = 2;
// Ein Muster, das im Bild selbst liegt -- Scanlines eines Upscalers, eine
// Textur aus Einzelzeilen --, kaemmt in einem Bild nur in eine Richtung: jede
// mittlere Zeile ist dunkler als ihre Nachbarn, oder jede heller. Bewegung
// zwischen zwei Halbbildern hat eine Vorder- und eine Hinterkante und kaemmt in
// beide. Ein Bild zaehlt deshalb nur, wenn die seltenere Richtung mindestens ein
// Achtel der Treffer stellt. Gemessen an den Rohaufnahmen: echte Kammbilder
// selten darunter, Scanlines und Streifen in jedem Bild bei null.
static const uint64_t kCombSignShare = 8;
// The same question asked of a small part of the picture. A frame-wide fraction
// asks "how much of the picture combed", and something that moves in one corner
// of an otherwise still frame answers "hardly any of it" no matter how badly
// that corner combed -- a bobbing sprite covers a few per cent of the screen, so
// even if every one of its samples combs it lands under a three per cent bar.
// That is a menu whose selection moves, or a title screen with one animated
// character on it: unmistakably interlaced to look at, invisible to the average.
//
// So the frame is also cut into tiles and the worst one asked on its own. What
// makes this safe rather than just more sensitive is that the two things it must
// not react to -- sensor noise and composite dot crawl -- are spread out, and
// spread out evenly they score the same in a tile as they do in the whole frame.
// Concentrating the measurement only helps something that is itself
// concentrated. The tile bar therefore sits well above the frame bar: anything
// uniform enough to reach it in a tile would have tripped the frame test long
// before.
static const int kCombTilesX = 8;
static const int kCombTilesY = 6;
static const double kCombTileThreshold = 0.10;
// Below this a tile is ignored rather than judged. Guards the edges of odd
// geometries, where the division can leave a tile with a handful of samples in
// it and a single hit would read as a large fraction.
static const int kCombTileMinSamples = 64;
// Co-sited fields: the rows within a pair against neighbouring pairs, compared
// only where the comparison means something -- across an edge, which is where
// the two rows of a doubled line agree and two picture lines do not, and where
// nothing moved, because motion is what makes the two moments of one line differ.
// Averaged over the whole frame instead, flat areas drown the edges and a
// moving 240p game reads as full resolution.
//
// Measured on the raw clips (576i and 480i) and on co-sited frames built from
// their fields: interlaced 0.43 to 1.00, co-sited 0.04 to 0.43, both ends
// coming from racing at full speed; still pictures sit near 0.9 and 0.1. In
// between nothing is decided and the next window asks again.
static const int kPairEdge = 24;
static const int kPairStill = 16;
static const double kPairCoSited = 0.30;
static const double kPairWoven = 0.55;
// Around a hundred edge samples a frame. A dark screen with a logo on it stays
// undecided rather than being judged on a handful.
static const uint64_t kPairMinSamples = 2000;
// Unter 720 Zeilen an einem Analogeingang, mit 25 oder 30 Bildern in der
// Sekunde: jedes Bild ist ein gewebtes Halbbildpaar, das gibt das Format vor.
// Offen ist dann nur, ob die Halbbilder versetzt (480i/576i) oder deckungsgleich
// (240p/288p) liegen, und das beantworten die Zeilenpaare auch an einem
// stehenden Bild. Ein Pausemenue, in dem nur Schrift pulsiert, kaemmt zu wenig
// fuer die Kammpruefung und waere sonst bis zur ersten echten Bewegung
// ungefiltert.
static const double kFieldPairMaxFps = 32.0;
// Ab wo die gemessene Bildrate die raeumliche Messung ueberstimmen darf --
// die Begruendung steht bei SetFrameRateHint im Header. Beide Schwellen liegen
// weit von dem weg, was sie trennen sollen: gewebte Halbbilder kommen mit 25
// bis knapp 30 Bildern in der Sekunde an, progressive HD-Quellen mit 50 oder
// 60. Dazwischen ist nichts, was gemessen werden koennte.
static const int kRateVetoMinHeight = 720;
static const double kRateVetoMinFps = 48.0;

void VideoRenderer::ResetRangeAnalysis() {
  rangeVerdict_ = RangeVerdict::Pending;
  rangeFramesSeen_ = 0;
  rangeSamples_ = 0;
  rangeBelow16_ = 0;
  rangeAbove235_ = 0;
  rangeMin_ = 255;
  rangeMax_ = 0;
}

void VideoRenderer::ResetAnalysis() {
  ResetRangeAnalysis();

  interlaceVerdict_ = InterlaceVerdict::Pending;
  coSitedFields_ = false;
  coSitedPhase_ = 0;
  rateVetoLogged_ = false;
  combFramesSeen_ = 0;
  combSamples_ = 0;
  combHits_ = 0;
  combFrameHits_ = 0;
  combFramesAnalysed_ = 0;
  combTileOnly_ = 0;
  combOneSided_ = 0;
  combFrameBest_ = 0.0;
  combTileBest_ = 0.0;
  pairInner_ = 0;
  pairOuter_ = 0;
  pairSamples_ = 0;

  boundsValid_ = false;
  accAny_ = false;
  boundsFramesSeen_ = 0;

  gridFramesSeen_ = 0;
  gridLooks_ = 0;
  gridEnergy_.clear();
  gridPeriod_ = 0.0;
  gridSearchWide_ = true;
  gridDetectRun_ = 0;
  gridSuggest_ = 0;
  gridBlur_ = 0.0;
  blurLooks_ = 0;
  blurFitFor_[0] = 0.0;

  signalVerdict_ = SignalVerdict::Unknown;
  signalFramesSeen_ = 0;
  signalSinceTick_ = 0;
  signalPrev_.clear();

  ResetChroma();
  ResetCrawl();
}

bool VideoRenderer::ChromaLayout(ChromaPlanes* planes) const {
  // Alle YUV-Formate, die hier ankommen koennen. Hier stand einmal nur das
  // gepackte 4:2:2 mit der Begruendung, ein Analogdecoder liefere die planaren
  // nicht -- das stimmt fuer diese Karte, ist aber die falsche Frage: die
  // Farbmessung haengt am Format des Bildes, nicht an der Herkunft, und eine
  // Karte, die NV12 liefert, hat sonst gar keine.
  //
  // MJPG fehlt nicht: es kommt hier nie an. Der Graph haengt dafuer einen
  // Decoder davor (siehe video_capture.cpp), und was hier eintrifft, ist
  // dessen Ausgabe -- also eines der Formate unten.
  const size_t w = (size_t)source_.width;
  const size_t h = (size_t)source_.height;
  if (w < 2 || h < 2) return false;

  ChromaPlanes r;
  switch (kind_) {
    case FormatKind::Yuy2:
    case FormatKind::Yvyu:
    case FormatKind::Uyvy: {
      // Gepacktes 4:2:2. Vier Bytes decken zwei Bildpunkte ab, die beiden
      // Farbdifferenzen liegen zwischen deren Luma. Nur waagerecht
      // unterabgetastet -- jede Bildzeile hat ihre eigene Farbe.
      if (kind_ == FormatKind::Yuy2) {         // Y U Y V
        r.yOff = 0; r.uOff = 1; r.vOff = 3;
      } else if (kind_ == FormatKind::Yvyu) {  // Y V Y U
        r.yOff = 0; r.uOff = 3; r.vOff = 1;
      } else {                                 // U Y V Y
        r.yOff = 1; r.uOff = 0; r.vOff = 2;
      }
      r.yPitch = r.uPitch = r.vPitch = w * 2;
      r.yStep = 2;
      r.uStep = r.vStep = 4;
      r.cxShift = 1;
      r.cyShift = 0;
      r.needed = w * 2 * h;
      break;
    }
    case FormatKind::Nv12: {
      // Halbplanar 4:2:0: erst die ganze Lumaebene, dahinter eine Ebene mit U
      // und V im Wechsel und halber Hoehe. Eine Farbzeile gilt fuer zwei
      // Bildzeilen, daher cyShift.
      r.yOff = 0;
      r.yPitch = w;
      r.yStep = 1;
      r.uOff = w * h;
      r.vOff = w * h + 1;
      r.uPitch = r.vPitch = w;
      r.uStep = r.vStep = 2;
      r.cxShift = r.cyShift = 1;
      r.needed = w * h + w * (h / 2);
      break;
    }
    case FormatKind::Planar420: {
      // Voll planar 4:2:0: drei getrennte Ebenen, die beiden Farbebenen je ein
      // Viertel so gross. YV12 legt V vor U, I420 und IYUV umgekehrt -- das
      // steht schon in planarUvSwapped_.
      const size_t cw = w / 2, ch = h / 2;
      const size_t first = w * h;
      const size_t second = first + cw * ch;
      r.yOff = 0;
      r.yPitch = w;
      r.yStep = 1;
      r.uOff = planarUvSwapped_ ? second : first;
      r.vOff = planarUvSwapped_ ? first : second;
      r.uPitch = r.vPitch = cw;
      r.uStep = r.vStep = 1;
      r.cxShift = r.cyShift = 1;
      r.needed = second + cw * ch;
      break;
    }
    case FormatKind::P010: {
      // Wie NV12, nur sechzehn Bit je Probe. Gelesen wird das obere Byte, und
      // das ist hier kein Verlust an der richtigen Stelle: P010 parkt die zehn
      // Bits oben, das obere Byte sind also genau deren obere acht, und die
      // Farbmitte bleibt die Farbmitte (512 -> 0x8000 -> 128). Gemessen wird
      // ohnehin ein Blockmittel, die fehlenden zwei Bit fallen darin nicht auf.
      r.yOff = 1;
      r.yPitch = w * 2;
      r.yStep = 2;
      r.uOff = w * h * 2 + 1;
      r.vOff = w * h * 2 + 3;
      r.uPitch = r.vPitch = w * 2;
      r.uStep = r.vStep = 4;
      r.cxShift = r.cyShift = 1;
      r.needed = w * h * 2 + w * (h / 2) * 2;
      break;
    }
    default:
      // RGB laeuft ueber einen eigenen Weg, siehe AnalyzeChroma -- und das ist
      // an dieser Karte nicht der Ausnahmefall, sondern der Regelfall.
      return false;
  }
  *planes = r;
  return true;
}

// Gemessen wird nicht die Farbe eines Pixels, sondern die eines Bloecks --
// und das ist der ganze Trick.
//
// Der naheliegende Weg, den mittleren Abstand von der Farbmitte zu nehmen,
// funktioniert naemlich nicht, und zwar genau in dem Fall, fuer den die Messung
// da ist. Steht der falsche Farbtraeger, ist das Bild grau mit Regenbogengries
// darin, und dieser Gries ist pixelweise kraeftig bunt: am 29.08. an einem
// GameCube gemessen, der als NTSC M (Japan) statt PAL 60 dekodiert wurde, kam
// pixelweise 0,132 heraus -- ein Wert, den ein farbiges Bild kaum uebertrifft.
// Der Gries ist die Schwebung zwischen 4,43 und 3,58 MHz, und die ist bunt.
//
// Was ihn von Farbe trennt, ist nicht die Staerke, sondern der Zusammenhalt.
// Ein rotes Kart bleibt rot, wenn man darueber mittelt; die Schwebung
// durchlaeuft in sechzehn Bildpunkten einen ganzen Farbkreis und mittelt sich
// zu grau weg. Sechzehn, weil die Schwebung von 0,85 MHz bei 13,5 MHz Abtastung
// eine Periode von knapp sechzehn Proben hat -- ein schmalerer Block erwischte
// nur einen Teil davon und liesse einen Rest stehen.
static const int kChromaBlockW = 16;
static const int kChromaBlockH = 4;
// Nicht jeder Block, sondern ein Raster daraus. Fuer 720x480 sind das gut
// fuenfhundert Bloecke, und mehr sagt ueber "ist da Farbe" nichts Neues.
static const int kChromaBlockStepX = 32;
static const int kChromaBlockStepY = 16;

// Ab wann ein Block als dunkel zaehlt, auf der Luma-Skala 0..255.
//
// Schwarz liegt im begrenzten Bereich bei 16, und darueber muss Platz bleiben:
// gemeint sind nicht nur die schwarzen Bloecke, sondern das dunkle Ende
// ueberhaupt -- Schatten, Nachthimmel, der Rahmen um ein Menue. Mitten darf
// nicht hinein, denn dort *gehoert* Farbe hin.
static const int kChromaDarkLuma = 56;

// Wie viele dunkle Bloecke es mindestens braucht, damit ihr Mittel etwas
// aussagt. Ein Bild, das durchweg hell ist, hat schlicht kein dunkles Ende,
// und dann muss die Pruefung schweigen statt zu raten.
static const uint64_t kChromaDarkBlocksWanted = 200;
// Genug, dass ein einzelnes graues Titelbild die Auskunft nicht traegt. Bei
// jedem achten Bild und 30 Bildern je Sekunde sind das knapp drei Sekunden.
static const int kChromaFramesWanted = 10;

// Im dichten Takt weniger, und das ist keine Nachlaessigkeit, sondern folgt
// aus demselben Grund.
//
// Was die zehn Bilder oben abwehren, ist ein Bild, das gerade nichts sagt:
// eine graue Blende, ein Titel auf schwarz. Dagegen hilft nicht die Zahl der
// Bilder, sondern die Spanne, ueber die sie verteilt sind -- zehn Bilder bei
// jedem achten decken achtzig Bilder Handlung ab. Im dichten Takt decken zehn
// Bilder ein Drittel einer Sekunde ab, und zehn aufeinanderfolgende Bilder
// eines Films sind beinahe dasselbe Bild. Das vierte bis zehnte fuegt der
// Auskunft fast nichts hinzu, was die ersten drei nicht schon gesagt haben;
// es kostet nur Wartezeit, und zwar bei jedem Kandidaten einzeln.
//
// Die eigentliche Stichprobe steckt ohnehin nicht in den Bildern, sondern in
// den Bloecken: ein 720x480-Bild liefert je Durchgang mehrere hundert davon,
// und kChromaDarkBlocksWanted bleibt deshalb unveraendert bei 200. Wo ein
// helles Bild die dunklen Bloecke nun nicht mehr zusammenbekommt, schweigt die
// Messung -- das ist die richtige Richtung, sie raet nicht.
//
// Gemessen am 31.08. gegen den Stand mit zehn: mit drei, fuenf und zehn
// Bildern kamen dieselben Zahlen heraus -- NTSC M 0,017/0,018, PAL M
// 0,023/0,024, NTSC 4.43 0,065, PAL 60 0,119, ueber je vier Laeufe --, und die
// dunklen Bereiche wurden auch mit dreien noch gemessen statt zu schweigen.
// Ein Bild weniger waere keins mehr: bei zweien ist ein einzelnes Bild die
// halbe Auskunft, und das Fenster hat nichts mehr, woran es sich mittelt.
//
// Der Schutz gegen das eine unpassende Bild sitzt im dichten Takt ohnehin
// woanders, naemlich in der Regel, dass ein Wert erst zaehlt, wenn er nicht
// mehr steigt -- siehe VerifyStandardColour. Ein Ausreisser verschiebt dort
// nicht das Ergebnis, er kostet ein Fenster mehr.
static const int kChromaFramesWantedDense = 3;

void VideoRenderer::AnalyzeChroma(const FrameView& frame) {
  // Gelesen wird das nur von der Normsuche, und die gibt es nur analog.
  if (!analogueSource_) return;
  if (++chromaFramesSeen_ % chromaSampleEvery_ != 0) return;

  const int w = source_.width;
  const int h = source_.height;
  if (w < 16 || h < 16) return;

  // Die oberen und unteren Zehntel bleiben aussen vor. Dort steht bei einer
  // analogen Quelle der Rand: Austastluecke, Kopfrauschen eines Bandes, der
  // schwarze Balken eines Letterbox-Bildes. Alles davon ist farblos, und alles
  // davon wuerde den Mittelwert genau in die Richtung ziehen, in die er nicht
  // gezogen werden darf -- gemessen wird ja, ob das Bild grau ist.
  const int y0 = h / 10;
  const int y1 = h - h / 10;
  uint64_t sum = 0;
  uint64_t count = 0;

  uint64_t darkSum = 0;
  uint64_t darkCount = 0;

  ChromaPlanes cp;
  size_t step = 4;
  if (ChromaLayout(&cp)) {
    if (cp.needed > frame.size) return;
    for (int by = y0; by + kChromaBlockH <= y1; by += kChromaBlockStepY) {
      for (int bx = 0; bx + kChromaBlockW <= w; bx += kChromaBlockStepX) {
        int su = 0, sv = 0, sy = 0, n = 0;
        for (int y = by; y < by + kChromaBlockH; y += 2) {
          const uint8_t* yRow = frame.data + cp.yOff + (size_t)y * cp.yPitch;
          const size_t cy = (size_t)(y >> cp.cyShift);
          const uint8_t* uRow = frame.data + cp.uOff + cy * cp.uPitch;
          const uint8_t* vRow = frame.data + cp.vOff + cy * cp.vPitch;
          for (int x = bx; x < bx + kChromaBlockW; x += 2) {
            const size_t cx = (size_t)(x >> cp.cxShift);
            su += (int)uRow[cx * cp.uStep];
            sv += (int)vRow[cx * cp.vStep];
            // Beide Bildpunkte, die sich diese Farbprobe teilen. Die
            // Helligkeit soll ueber demselben Stueck Bild stehen wie die
            // Farbe, sonst entscheidet an einer Kante der Zufall.
            sy += ((int)yRow[(size_t)x * cp.yStep] + (int)yRow[(size_t)(x + 1) * cp.yStep]) / 2;
            ++n;
          }
        }
        if (n == 0) continue;
        const int cu = su / n - 128;
        const int cv = sv / n - 128;
        // Auf 128 bezogen, den groessten Abstand von der Farbmitte, den ein
        // Byte hergibt; beide Differenzen zusammen landen damit auf derselben
        // Skala 0..255 wie der RGB-Weg unten.
        const uint64_t block = (uint64_t)((cu < 0 ? -cu : cu) + (cv < 0 ? -cv : cv));
        sum += block;
        count += 1;
        if (sy / n < kChromaDarkLuma) {
          darkSum += block;
          darkCount += 1;
        }

        // Die Zeilenalternation, siehe den gleichlautenden Block im RGB-Zweig.
        // Hier nur, wo die Farbe volle Zeilenaufloesung hat: ist sie
        // senkrecht unterabgetastet (4:2:0), hat die Karte je zwei Zeilen
        // schon zusammengefasst, und dabei ist genau das verschwunden, was
        // hier gemessen werden soll. U und V liegen bereits auf derselben
        // Skala um 128, also wird nichts umgerechnet.
        if (cp.cyShift == 0 && by + 6 < y1) {
          int cb[4] = {0, 0, 0, 0}, cr[4] = {0, 0, 0, 0};
          bool got = true;
          for (int k = 0; k < 4; ++k) {
            const size_t ay = (size_t)(by + k * 2);
            const uint8_t* aU = frame.data + cp.uOff + ay * cp.uPitch;
            const uint8_t* aV = frame.data + cp.vOff + ay * cp.vPitch;
            int au2 = 0, av2 = 0, m = 0;
            for (int x = bx; x < bx + kChromaBlockW; x += 2) {
              const size_t cx = (size_t)(x >> cp.cxShift);
              au2 += (int)aU[cx * cp.uStep];
              av2 += (int)aV[cx * cp.vStep];
              ++m;
            }
            if (m == 0) {
              got = false;
              break;
            }
            cb[k] = au2 / m - 128;
            cr[k] = av2 / m - 128;
          }
          if (got) {
            const int av = (cr[0] - cr[1] + cr[2] - cr[3]) / 4;
            const int au = (cb[0] - cb[1] + cb[2] - cb[3]) / 4;
            chromaAltVSum_ += (uint64_t)(av < 0 ? -av : av);
            chromaAltUSum_ += (uint64_t)(au < 0 ? -au : au);
            chromaAltCount_ += 1;
          }
        }
      }
    }
  } else if (kind_ == FormatKind::Rgb) {
    // Die Karte rechnet dann selbst nach RGB um, und danach heisst farblos
    // schlicht R = G = B. Das ist sogar der sauberere Weg: greift der
    // Farbkiller im Decoder, kommen die drei Kanaele exakt gleich heraus, und
    // der Abstand zwischen groesstem und kleinstem ist nicht ungefaehr null,
    // sondern null.
    //
    // Dieser Zweig ist nicht der Sonderfall. Die SA7160 liefert am
    // Composite-Eingang RGB32, und ohne ihn haette die Farbpruefung genau dort
    // nie eine Messung zustande gebracht, wo sie gebraucht wird.
    step = source_.layout == PixelLayout::Bgr24 ? 3 : 4;
    const size_t pitch = (size_t)w * step;
    if (pitch * (size_t)h > frame.size) return;
    for (int by = y0; by + kChromaBlockH <= y1; by += kChromaBlockStepY) {
      for (int bx = 0; bx + kChromaBlockW <= w; bx += kChromaBlockStepX) {
        int sr = 0, sg = 0, sb = 0, n = 0;
        for (int y = by; y < by + kChromaBlockH; y += 2) {
          const uint8_t* row = frame.data + (size_t)y * pitch;
          for (int x = bx; x < bx + kChromaBlockW; x += 2) {
            const uint8_t* px = row + (size_t)x * step;
            sb += px[0];
            sg += px[1];
            sr += px[2];
            ++n;
          }
        }
        if (n == 0) continue;
        const int r = sr / n, g = sg / n, b = sb / n;
        const int hi = r > g ? (r > b ? r : b) : (g > b ? g : b);
        const int lo = r < g ? (r < b ? r : b) : (g < b ? g : b);
        sum += (uint64_t)(hi - lo);
        count += 1;
        // Luma zurueckgerechnet statt einfach die Helligkeit genommen. Die
        // Karte hat mit BT.601 nach RGB gerechnet, dieselben Gewichte holen Y
        // exakt wieder heraus -- und zwar das Y des Signals, nicht das des
        // Farbfehlers. Rotes Schwarz (R 60, G 10, B 10) ergibt so 25 und
        // bleibt dunkel; als Mittelwert der drei Kanaele waeren es 27, als
        // groesster Kanal schon 60, und damit fiele der Block genau dann aus
        // der Messung, wenn er gebraucht wird.
        const int luma = (299 * r + 587 * g + 114 * b) / 1000;
        if (luma < kChromaDarkLuma) {
          darkSum += (uint64_t)(hi - lo);
          darkCount += 1;
        }

        // Und derselbe Block noch einmal, aber ueber vier Halbbildzeilen statt
        // zwei -- die Zeilenalternation, siehe chromaAltV.
        //
        // Das Bild kommt gewoben herein, Halbbild an Halbbild verschraenkt
        // (deshalb sucht AnalyzeInterlace ueberhaupt nach Kammartefakten).
        // Benachbarte Zeilen *desselben* Halbbilds sind damit die Bildzeilen
        // y und y+2, und genau zwischen denen kehrt PAL die Phase um. Vier
        // davon reichen, um das Umklappen vom glatten Verlauf zu trennen:
        // eine Kante oder ein Farbverlauf hebt sich in der Wechselsumme
        // weitgehend auf, ein Vorzeichenwechsel je Zeile addiert sich darin
        // auf.
        //
        // Gerechnet wird in Cb/Cr und nicht in U/V, weil beide Achsen dann
        // dieselbe Spanne haben und die eine Zahl gegen die andere gehalten
        // werden darf. Darauf kommt es an: PAL klappt nur Cr um, echtes
        // Bilddetail klappt beide gleichermassen.
        if (by + 6 < y1) {
          int cb[4] = {0, 0, 0, 0}, cr[4] = {0, 0, 0, 0};
          bool got = true;
          for (int k = 0; k < 4; ++k) {
            const uint8_t* aRow = frame.data + (size_t)(by + k * 2) * pitch;
            int ar = 0, ag = 0, ab = 0, m = 0;
            for (int x = bx; x < bx + kChromaBlockW; x += 2) {
              const uint8_t* px = aRow + (size_t)x * step;
              ab += px[0];
              ag += px[1];
              ar += px[2];
              ++m;
            }
            if (m == 0) {
              got = false;
              break;
            }
            const int r2 = ar / m, g2 = ag / m, b2 = ab / m;
            cb[k] = (-169 * r2 - 331 * g2 + 500 * b2) / 1000;
            cr[k] = (500 * r2 - 419 * g2 - 81 * b2) / 1000;
          }
          if (got) {
            const int av = (cr[0] - cr[1] + cr[2] - cr[3]) / 4;
            const int au = (cb[0] - cb[1] + cb[2] - cb[3]) / 4;
            chromaAltVSum_ += (uint64_t)(av < 0 ? -av : av);
            chromaAltUSum_ += (uint64_t)(au < 0 ? -au : au);
            chromaAltCount_ += 1;
          }
        }
      }
    }
  } else {
    return;
  }
  if (count == 0) return;

  chromaSum_ += sum;
  chromaCount_ += count;
  chromaDarkSum_ += darkSum;
  chromaDarkCount_ += darkCount;
  ++chromaFramesAnalysed_;
}

float VideoRenderer::chromaEnergy() const {
  if (chromaFramesAnalysed_ < chromaFramesWanted_ || chromaCount_ == 0) return -1.0f;
  // Beide Wege liefern einen Wert im Bereich 0..255 je Block, siehe
  // AnalyzeChroma. Die Zahlen sind nicht auf denselben Farbton geeicht -- der
  // RGB-Weg faellt bei gleichem Bild etwas hoeher aus --, aber darum geht es
  // nicht: unterschieden wird farbig von grau, und grau ist auf beiden Wegen
  // dieselbe Null.
  return (float)((double)chromaSum_ / (double)chromaCount_ / 255.0);
}

float VideoRenderer::darkChromaEnergy() const {
  if (chromaFramesAnalysed_ < chromaFramesWanted_) return -1.0f;
  // Eigene Untergrenze: die Gesamtmessung hat immer Bloecke, diese hier nicht
  // unbedingt. Ein helles Standbild ohne dunkle Stelle darf keine Aussage
  // erfinden, es muss "weiss nicht" sagen duerfen.
  if (chromaDarkCount_ < kChromaDarkBlocksWanted) return -1.0f;
  return (float)((double)chromaDarkSum_ / (double)chromaDarkCount_ / 255.0);
}

float VideoRenderer::chromaLitFraction() const {
  if (chromaFramesAnalysed_ < chromaFramesWanted_ || chromaCount_ == 0) return -1.0f;
  // Ohne eigene Untergrenze fuer die hellen Bloecke, anders als oben: dass es
  // keine gibt, ist hier kein fehlender Messwert, sondern das Ergebnis.
  const uint64_t lit = chromaCount_ > chromaDarkCount_ ? chromaCount_ - chromaDarkCount_ : 0;
  return (float)((double)lit / (double)chromaCount_);
}

// Auf dieselbe Skala 0..255 wie chromaEnergy gebracht: gemessen wird in Cb/Cr
// mit einer Spanne von je +-127,5, und der Wechselanteil davon ist noch einmal
// halb so gross. Die Zahl selbst muss nur gegen die andere Achse und gegen die
// anderen Normen zu halten sein -- die Skala ist da, damit sie neben den
// uebrigen Farbzahlen im Protokoll lesbar bleibt.
float VideoRenderer::chromaAltV() const {
  if (chromaFramesAnalysed_ < chromaFramesWanted_ || chromaAltCount_ == 0) return -1.0f;
  return (float)((double)chromaAltVSum_ / (double)chromaAltCount_ / 255.0);
}

float VideoRenderer::chromaAltU() const {
  if (chromaFramesAnalysed_ < chromaFramesWanted_ || chromaAltCount_ == 0) return -1.0f;
  return (float)((double)chromaAltUSum_ / (double)chromaAltCount_ / 255.0);
}

void VideoRenderer::ResetChroma() {
  chromaFramesSeen_ = 0;
  chromaFramesAnalysed_ = 0;
  chromaSum_ = 0;
  chromaCount_ = 0;
  chromaDarkSum_ = 0;
  chromaDarkCount_ = 0;
  chromaAltVSum_ = 0;
  chromaAltUSum_ = 0;
  chromaAltCount_ = 0;
}

void VideoRenderer::SetChromaCadence(int everyNth) {
  const int want = everyNth < 1 ? 1 : everyNth;
  if (want == chromaSampleEvery_) return;
  // Der Takt aendert sich mitten in einer Messung nicht sinnvoll: die schon
  // gezaehlten Bilder stammen aus dem alten. Also von vorn.
  chromaSampleEvery_ = want;
  // Und die Zahl der Bilder haengt am Takt, siehe kChromaFramesWantedDense:
  // gefordert ist eine Spanne, nicht eine Anzahl.
  chromaFramesWanted_ = want == 1 ? kChromaFramesWantedDense : kChromaFramesWanted;
  ResetChroma();
}

bool VideoRenderer::LumaLayout(size_t* offset, size_t* step) const {
  switch (kind_) {
    case FormatKind::Yuy2:
    case FormatKind::Yvyu: *offset = 0; *step = 2; return true;
    case FormatKind::Uyvy: *offset = 1; *step = 2; return true;
    case FormatKind::Nv12:
    case FormatKind::Planar420: *offset = 0; *step = 1; return true;
    // Das obere Byte der sechzehn. P010 parkt die zehn Bits oben, das obere
    // Byte sind also deren obere acht -- dieselbe Skala wie bei allen anderen,
    // weshalb auch die 16/235-Grenzen der Pegelerkennung weiter stimmen. Ohne
    // diese Zeile war P010 das einzige Format, in dem gar nichts gemessen wird.
    case FormatKind::P010: *offset = 1; *step = 2; return true;
    case FormatKind::Rgb:
      // Green stands in for luma. It carries most of it, and it costs one read
      // instead of three.
      *offset = 1;
      *step = source_.layout == PixelLayout::Bgr24 ? 3 : 4;
      return true;
    default: return false;
  }
}

// Anything above this is picture rather than border. Analogue black does not
// arrive at zero and it is not quiet, so the bar sits a little above where the
// blacker-than-black of a limited range signal would be.
static const int kContentLuma = 24;
// Every ninth frame, not every third, and every second column rather than all of
// them. This is the only one of the three analyses that never finishes -- the
// level and interlace verdicts latch and stop -- so it is the only one still
// costing anything once the picture has settled, and it was costing enough to
// matter: a full width scan of every third frame lands ten times a second, and
// measured against the deinterlacer, ten per cent of its field switches were
// arriving more than ten milliseconds late. That is a stutter you can see.
//
// The border is a fixed property of the signal and in no hurry, so the same
// answer arrives just as reliably from a sixth of the work.
static const int kBoundsSampleEvery = 9;
static const int kBoundsFramesWanted = 5;
static const int kBoundsColumnStep = 2;

// An analogue frame does not stop cleanly at its last line. Measured on a
// GameCube in PAL60 through this card: the bottom line of every frame arrives as
// green 82 across the full width, then fourteen black lines, then the picture.
// The search for what is not black read that line as picture and reported no
// bottom border at all -- and since it is lit in every column, it dragged the
// two side edges out with it.
//
// So a lit strip at the very edge only counts as picture when it is joined to
// the picture. A thin one with black between it and everything else is the
// signal ending, and the edge belongs on the far side of it.
static const int kEdgeNoiseMax = 4;  // how thick the strip may be, in lines
static const int kEdgeNoiseGap = 8;  // and how much black has to follow it

// Where the picture starts, walking in from one end of a lit/unlit mask. One
// entry covers `scale` lines or pixels. Returns `first` unchanged whenever there
// is nothing to skip, so the caller can simply search for lit from here, and
// `last + dir` when there is no picture behind the strip at all.
static int SkipEdgeNoise(const std::vector<uint8_t>& lit, int first, int last, int dir, int scale) {
  const int end = last + dir;
  int i = first;
  while (i != end && !lit[(size_t)i]) i += dir;
  if (i == end) return first;  // nothing lit from this side
  int strip = 0;
  while (i != end && lit[(size_t)i]) { i += dir; ++strip; }
  if (strip * scale > kEdgeNoiseMax) return first;  // too thick to be an artefact
  int gap = 0;
  while (i != end && !lit[(size_t)i]) { i += dir; ++gap; }
  // Nothing behind the strip: the frame is black apart from the signal ending,
  // which says as little as an entirely black one. Fades and scene changes are
  // full of these, and taking the strip for the picture there is what put the
  // edge back on the last line every few seconds.
  if (i == end) return end;
  if (gap * scale < kEdgeNoiseGap) return first;  // joined to the picture
  return i;
}

void VideoRenderer::AnalyzeContentBounds(const FrameView& frame) {
  if (++boundsFramesSeen_ % kBoundsSampleEvery != 0) return;

  const int w = source_.width;
  const int h = source_.height;
  if (w < 16 || h < 16) return;

  size_t offset = 0, step = 1;
  if (!LumaLayout(&offset, &step)) return;
  const size_t pitch = (size_t)w * step;
  if (pitch * (size_t)h > frame.size) return;

  if ((int)columnHits_.size() != w) columnHits_.assign((size_t)w, 0);
  std::fill(columnHits_.begin(), columnHits_.end(), 0);

  // A row counts as picture only when a decent stretch of it is above black. One
  // bright speck of analogue noise in the letterbox must not widen the crop.
  const int minRun = w / (50 * kBoundsColumnStep) > 2 ? w / (50 * kBoundsColumnStep) : 2;
  const int rows = (h + 1) / 2;
  if ((int)rowLit_.size() != rows) rowLit_.assign((size_t)rows, 0);
  int litRows = 0;
  for (int i = 0; i < rows; ++i) {
    const uint8_t* row = frame.data + offset + (size_t)(i * 2) * pitch;
    int lit = 0;
    for (int x = 0; x < w; x += kBoundsColumnStep) {
      if (row[(size_t)x * step] > kContentLuma) {
        ++lit;
        ++columnHits_[(size_t)x];
      }
    }
    rowLit_[(size_t)i] = lit >= minRun ? 1 : 0;
    litRows += rowLit_[(size_t)i];
  }
  if (litRows == 0) return;  // an entirely black frame says nothing

  int top = -1, bottom = -1;
  for (int i = SkipEdgeNoise(rowLit_, 0, rows - 1, 1, 2); i < rows; ++i) {
    if (rowLit_[(size_t)i]) { top = i * 2; break; }
  }
  for (int i = SkipEdgeNoise(rowLit_, rows - 1, 0, -1, 2); i >= 0; --i) {
    if (rowLit_[(size_t)i]) { bottom = i * 2; break; }
  }
  if (top < 0 || bottom < top) return;

  // A strip the row scan just dropped is still sitting in the column counts, and
  // being lit right across it would drag both side edges out to the frame. Read
  // those few lines again and take them back out. Rescanning the picture instead
  // would cost a second pass over the whole frame, which this analysis cannot
  // afford; taking back a line or two costs nothing.
  for (int i = 0; i < rows; ++i) {
    if (!rowLit_[(size_t)i] || (i * 2 >= top && i * 2 <= bottom)) continue;
    const uint8_t* row = frame.data + offset + (size_t)(i * 2) * pitch;
    for (int x = 0; x < w; x += kBoundsColumnStep) {
      if (row[(size_t)x * step] > kContentLuma) --columnHits_[(size_t)x];
    }
    --litRows;
  }
  if (litRows <= 0) return;

  // Same idea the other way round: a column has to be lit in a fair number of
  // the rows that carry picture at all.
  const int minCol = litRows / 20 > 1 ? litRows / 20 : 1;
  const int cols = (w + kBoundsColumnStep - 1) / kBoundsColumnStep;
  if ((int)colLit_.size() != cols) colLit_.assign((size_t)cols, 0);
  for (int i = 0; i < cols; ++i) {
    colLit_[(size_t)i] = columnHits_[(size_t)(i * kBoundsColumnStep)] >= minCol ? 1 : 0;
  }
  int left = -1, right = -1;
  for (int i = SkipEdgeNoise(colLit_, 0, cols - 1, 1, kBoundsColumnStep); i < cols; ++i) {
    if (colLit_[(size_t)i]) { left = i * kBoundsColumnStep; break; }
  }
  for (int i = SkipEdgeNoise(colLit_, cols - 1, 0, -1, kBoundsColumnStep); i >= 0; --i) {
    if (colLit_[(size_t)i]) { right = i * kBoundsColumnStep; break; }
  }
  if (left < 0 || right < left) return;

  // Stored top-down. The bottom-up layouts are read in buffer order, so the two
  // vertical edges swap on the way out.
  if (source_.bottomUp) {
    const int t = h - 1 - bottom;
    bottom = h - 1 - top;
    top = t;
  }
  // Both scans step, so each far edge can fall one step short.
  if (right + kBoundsColumnStep <= w - 1) right += kBoundsColumnStep - 1;
  // The row scan steps by two, so the bottom edge can be one line short.
  if (bottom + 1 < h) ++bottom;

  if (!accAny_) {
    accL_ = left; accT_ = top; accR_ = right; accB_ = bottom;
    accAny_ = true;
  } else {
    if (left < accL_) accL_ = left;
    if (top < accT_) accT_ = top;
    if (right > accR_) accR_ = right;
    if (bottom > accB_) accB_ = bottom;
  }

  if (boundsFramesSeen_ / kBoundsSampleEvery < kBoundsFramesWanted) return;

  // Logged when it moves, not every window: the border is a fixed property of
  // the signal, so a line that keeps reappearing means something is wrong.
  const bool changed = !boundsValid_ || accL_ != boundsL_ || accT_ != boundsT_ ||
                       accR_ != boundsR_ || accB_ != boundsB_;
  boundsL_ = accL_; boundsT_ = accT_; boundsR_ = accR_; boundsB_ = accB_;
  boundsValid_ = true;
  boundsFramesSeen_ = 0;
  accAny_ = false;
  if (changed) {
    CAP_LOG("Picture content measured: x %d..%d, y %d..%d (border left %d, right %d, top %d, "
            "bottom %d)",
            boundsL_, boundsR_, boundsT_, boundsB_, boundsL_, source_.width - 1 - boundsR_,
            boundsT_, source_.height - 1 - boundsB_);
  }
}

// ---------------------------------------------------------------- pixel grid
//
// Where the console's pixels sit on the card's samples. "Source width" says how
// many there are, not where: a console draws its 256 or 320 pixels across about
// 47.5 us of the line, the card samples about 53, and the console's dot clock
// is its own -- a PAL SNES lands on 864/341 = 2.534 samples per pixel, 650
// samples from 24 on, where "256 across 720" would put 2.81 from 0 and be a
// whole pixel off every nine.
//
// Every pixel boundary is a possible edge, so the summed horizontal steps of the
// picture repeat with the pixel pitch. The strongest repeat within the range
// the setting allows gives the pitch, its phase the boundaries. Sprites move by
// whole pixels, so motion only adds evidence. Cheap enough after Present: a
// quarter of the lines every fifth frame, and the frequency search once in
// fifty frames, narrow once a grid has been found.
static const int kGridSampleEvery = 5;
static const int kGridLooks = 10;
// Strongest repeat over its noise; a picture without a grid reaches about 2.
static const double kGridConfidence = 4.0;
// Without a width set, the bar for telling the user. Measured on raw frames:
// PAL SNES 5.6 and up; GameCube and Wii, menus included, 3.6 at most.
static const double kGridSuggest = 5.0;
static const int kGridSuggestRuns = 3;

// The subcarrier and its second harmonic folded back below Nyquist: on PAL at
// 720 samples the latter sits at 2.91 samples, and 3D games do show it.
bool VideoRenderer::NearCarrier(double f) const {
  const double fc = 1.0 / std::max(1.5, carrierSamples_ * (double)source_.width / 720.0);
  const double f2 = std::abs(2.0 * fc - std::round(2.0 * fc));
  return std::abs(f / fc - 1.0) < 0.015 || std::abs(f / f2 - 1.0) < 0.015;
}

void VideoRenderer::AnalyzePixelGrid(const FrameView& frame) {
  const bool detect = gridWanted_ <= 0;
  if (detect && (!gridDetect_ || gridSuggest_ > 0)) return;
  if (!boundsValid_) return;
  if (++gridFramesSeen_ % kGridSampleEvery != 0) return;
  if (!detect && gridPeriod_ > 0.0 && analogueSource_) MeasureCardBlur(frame);

  const int w = source_.width;
  const int h = source_.height;
  size_t offset = 0, step = 1;
  if (!LumaLayout(&offset, &step)) return;
  const size_t pitch = (size_t)w * step;
  if (pitch * (size_t)h > frame.size) return;
  const int x0 = boundsL_, x1 = boundsR_;
  if (x1 - x0 < 64) return;
  if ((int)gridEnergy_.size() != w) gridEnergy_.assign((size_t)w, 0.0f);

  // gridEnergy_[x] is the step between samples x-1 and x, which sits on the
  // texel boundary x.
  for (int y = boundsT_; y <= boundsB_; y += 4) {
    const int row = source_.bottomUp ? h - 1 - y : y;
    const uint8_t* p = frame.data + offset + (size_t)row * pitch;
    int prev = p[(size_t)x0 * step];
    for (int x = x0 + 1; x <= x1; ++x) {
      const int v = p[(size_t)x * step];
      gridEnergy_[(size_t)x] += (float)std::abs(v - prev);
      prev = v;
    }
  }
  if (++gridLooks_ < kGridLooks) return;

  // The picture's own edges are one step from black, not a grid.
  const int a = x0 + 4, b = x1 - 3;
  const int n = b - a + 1;
  double mean = 0.0;
  for (int x = a; x <= b; ++x) mean += gridEnergy_[(size_t)x];
  mean /= n;
  double noise = 0.0;
  for (int x = a; x <= b; ++x) {
    const double d = gridEnergy_[(size_t)x] - mean;
    noise += d * d;
  }
  // Half of it stays for the next evaluation, so a scene change is outvoted
  // within a few.
  gridLooks_ = kGridLooks / 2;
  if (noise <= 0.0) {
    for (float& e : gridEnergy_) e *= 0.5f;
    return;
  }

  constexpr double kTwoPi = 6.283185307179586;
  auto fit = [&](double f, double* re, double* im) {
    const double dc = std::cos(kTwoPi * f), ds = -std::sin(kTwoPi * f);
    double c = std::cos(kTwoPi * f * a), s = -std::sin(kTwoPi * f * a);
    double sr = 0.0, si = 0.0;
    for (int x = a; x <= b; ++x) {
      const double e = gridEnergy_[(size_t)x] - mean;
      sr += e * c;
      si += e * s;
      const double t = c * dc - s * ds;
      s = c * ds + s * dc;
      c = t;
    }
    *re = sr;
    *im = si;
    return sr * sr + si * si;
  };

  // The setting's count across at most the whole line and at least three
  // quarters of it, the latter being far narrower than any console draws.
  // Without one, 256 to 320 across.
  double lo = (double)(detect ? 256 : gridWanted_) / (double)w;
  double hi = (double)(detect ? 320 : gridWanted_) / (0.75 * (double)w);
  if (!detect && gridPeriod_ > 0.0 && !gridSearchWide_) {
    lo = std::max(lo, 0.985 / gridPeriod_);
    hi = std::min(hi, 1.015 / gridPeriod_);
  }
  hi = std::min(hi, 0.49);  // past Nyquist there is nothing left to find
  if (hi <= lo) {
    for (float& e : gridEnergy_) e *= 0.5f;
    return;
  }
  const double df = 1.0 / (8.0 * n);
  double best = -1.0, bestF = lo, re = 0.0, im = 0.0;
  for (double f = lo; f <= hi; f += df) {
    if (detect && NearCarrier(f)) continue;
    const double m = fit(f, &re, &im);
    if (m > best) { best = m; bestF = f; }
  }
  // Narrow it down: the peak is one lobe about 1/n wide.
  double l = bestF - df, r = bestF + df;
  for (int i = 0; i < 24; ++i) {
    const double m1 = l + (r - l) / 3.0, m2 = r - (r - l) / 3.0;
    if (fit(m1, &re, &im) < fit(m2, &re, &im)) l = m1; else r = m2;
  }
  const double f = 0.5 * (l + r);
  const double strength = std::sqrt(fit(f, &re, &im) / noise);
  for (float& e : gridEnergy_) e *= 0.5f;
  if (detect) {
    // The same grid, clearly, a few evaluations running -- about a second and
    // a half. A menu of a 3D game can hold a pattern that long, but not one
    // this strong.
    const double period = 1.0 / f;
    const bool same = gridDetectPeriod_ > 0.0 && std::abs(period / gridDetectPeriod_ - 1.0) < 0.005;
    gridDetectRun_ = strength < kGridSuggest || NearCarrier(f) ? 0 : same ? gridDetectRun_ + 1 : 1;
    gridDetectPeriod_ = period;
    if (gridDetectRun_ >= kGridSuggestRuns) {
      // By the dot clock, not the picture's width, which a dark scene narrows:
      // a 256 console fits about 285 of its pixels into a whole line, a 320 one
      // (Neo Geo) 320 and more.
      gridSuggest_ = w / period < 300.0 ? 256 : 320;
      CAP_LOG("Pixel grid: looks like pixel art, %.4f samples per pixel, %.1f pixels in %d..%d "
              "(strength %.1f), suggesting %d",
              period, (x1 - x0 + 1) / period, x0, x1, strength, gridSuggest_);
    }
    return;
  }
  if (strength < kGridConfidence) {
    // Keep the grid in use, but look across the whole range again next time.
    if (gridPeriod_ > 0.0 && !gridSearchWide_) {
      CAP_LOG("Pixel grid: unclear (strength %.1f), searching the whole range", strength);
    }
    gridSearchWide_ = true;
    return;
  }
  const double period = 1.0 / f;
  double off = std::fmod(-std::atan2(im, re) / kTwoPi * period, period);
  if (off < 0.0) off += period;
  const bool moved = gridPeriod_ <= 0.0 || std::abs(period - gridPeriod_) > 0.002 ||
                     std::abs(off - gridOffset_) > 0.15;
  gridPeriod_ = period;
  gridOffset_ = off;
  gridSearchWide_ = false;
  if (moved) {
    CAP_LOG("Pixel grid: %.4f samples per pixel, from %.2f, %.1f pixels in %d..%d (strength %.1f)",
            period, off, (x1 - x0 + 1) / period, x0, x1, strength);
  }
}

// ---------------------------------------------------------------- card blur
//
// How soft the card draws a console pixel, measured instead of assumed. With
// the grid known, a line is flat pixels on it, blurred; every blur on the list
// gets its least squares fit, and the one that leaves least behind is the
// card's. kCardBlur below is one card on one console through composite;
// another card, S-Video or RGB lands elsewhere, and the rebuild is only as good
// as the blur it assumes. Six lines of every fifth frame, after Present, for
// ten seconds; then it stops until the source changes.
static const int kBlurSigmas = 12;  // 0.3 to 1.4 samples at 720 a line
static const int kBlurRows = 6;
static const int kBlurLooks = 100;
static const double kBlurSmooth = 0.002;

static double BlurSigma(int i, int width) { return (0.3 + 0.1 * i) * width / 720.0; }

bool VideoRenderer::BuildBlurFit() {
  blurFitFor_[0] = gridPeriod_;
  blurFitFor_[1] = gridOffset_;
  blurPixels_ = 0;
  const double period = gridPeriod_;
  const double reach = 3.5 * BlurSigma(kBlurSigmas - 1, source_.width);
  // Whole pixels inside the picture, and the samples far enough in that every
  // pixel they see is one of them.
  const int k0 = (int)std::ceil((boundsL_ + 2 - gridOffset_) / period);
  const int k1 = (int)std::floor((boundsR_ - 2 - gridOffset_) / period) - 1;
  const int n = k1 - k0 + 1;
  const double lo0 = gridOffset_ + k0 * period;
  const int xa = (int)std::ceil(lo0 + reach);
  const int xb = (int)std::floor(lo0 + n * period - reach - 0.5);
  const int samples = xb - xa + 1;
  const int taps = (int)std::ceil(2.0 * reach / period) + 2;
  const int band = taps - 1, b1 = taps;
  if (n < 32 || samples < 64 || taps > n) return false;

  blurLead_.resize((size_t)samples);
  for (int i = 0; i < samples; ++i) {
    const double c = xa + i + 0.5;
    blurLead_[(size_t)i] = std::clamp((int)std::floor((c - reach - lo0) / period), 0, n - taps);
  }
  blurFits_.resize(kBlurSigmas);
  for (int s = 0; s < kBlurSigmas; ++s) {
    BlurFit& fit = blurFits_[(size_t)s];
    const double s2 = std::sqrt(2.0) * BlurSigma(s, source_.width);
    fit.weight.resize((size_t)samples * taps);
    // The normal equations, banded: m[k * b1 + j] is row k, column k - j.
    std::vector<double>& m = fit.chol;
    m.assign((size_t)n * b1, 0.0);
    for (int i = 0; i < samples; ++i) {
      const double c = xa + i + 0.5;
      const int lead = blurLead_[(size_t)i];
      float* wt = fit.weight.data() + (size_t)i * taps;
      for (int t = 0; t < taps; ++t) {
        const double lo = lo0 + (lead + t) * period;
        wt[t] = (float)(0.5 * (std::erf((lo + period - c) / s2) - std::erf((lo - c) / s2)));
      }
      for (int t = 0; t < taps; ++t) {
        for (int u = 0; u <= t; ++u) m[(size_t)(lead + t) * b1 + (t - u)] += (double)wt[t] * wt[u];
      }
    }
    for (int k = 0; k < n; ++k) {
      m[(size_t)k * b1] += kBlurSmooth * (k == 0 || k == n - 1 ? 1.0 : 2.0);
      if (k > 0) m[(size_t)k * b1 + 1] -= kBlurSmooth;
    }
    // Cholesky in place.
    for (int k = 0; k < n; ++k) {
      for (int j = std::min(band, k); j >= 0; --j) {
        const int col = k - j;
        double v = m[(size_t)k * b1 + j];
        for (int i = std::max(0, k - band); i < col; ++i) {
          v -= m[(size_t)k * b1 + (k - i)] * m[(size_t)col * b1 + (col - i)];
        }
        if (j > 0) {
          m[(size_t)k * b1 + j] = v / m[(size_t)col * b1];
        } else {
          if (v <= 0.0) return false;
          m[(size_t)k * b1] = std::sqrt(v);
        }
      }
    }
  }
  blurRow_.resize((size_t)samples);
  blurRhs_.resize((size_t)n);
  blurPixels_ = n;
  blurTaps_ = taps;
  blurBand_ = band;
  blurX0_ = xa;
  return true;
}

void VideoRenderer::MeasureCardBlur(const FrameView& frame) {
  if (gridBlur_ > 0.0) return;
  if (std::abs(gridPeriod_ - blurFitFor_[0]) > 0.002 || std::abs(gridOffset_ - blurFitFor_[1]) > 0.15) {
    BuildBlurFit();
  }
  if (blurPixels_ <= 0) return;
  size_t offset = 0, step = 1;
  if (!LumaLayout(&offset, &step)) return;
  const int w = source_.width, h = source_.height;
  const size_t pitch = (size_t)w * step;
  if (pitch * (size_t)h > frame.size) return;
  const int lines = boundsB_ - boundsT_ + 1;
  if (lines < 4 * kBlurRows) return;
  if (blurLooks_ == 0) std::fill(std::begin(blurRes_), std::end(blurRes_), 0.0);

  const int samples = (int)blurLead_.size(), n = blurPixels_, taps = blurTaps_, band = blurBand_;
  const int b1 = band + 1;
  for (int r = 0; r < kBlurRows; ++r) {
    // Spread over the picture, other lines every look.
    const int y = boundsT_ + (r * lines / kBlurRows + blurLooks_ * 7) % lines;
    const int row = source_.bottomUp ? h - 1 - y : y;
    const uint8_t* p = frame.data + offset + (size_t)row * pitch + (size_t)blurX0_ * step;
    for (int i = 0; i < samples; ++i) blurRow_[(size_t)i] = p[(size_t)i * step];
    for (int s = 0; s < kBlurSigmas; ++s) {
      const BlurFit& fit = blurFits_[(size_t)s];
      double* v = blurRhs_.data();
      std::fill(v, v + n, 0.0);
      for (int i = 0; i < samples; ++i) {
        const float* wt = fit.weight.data() + (size_t)i * taps;
        double* at = v + blurLead_[(size_t)i];
        const double x = blurRow_[(size_t)i];
        for (int t = 0; t < taps; ++t) at[t] += wt[t] * x;
      }
      // L L^T v = A^T x.
      const double* l = fit.chol.data();
      for (int k = 0; k < n; ++k) {
        double a = v[k];
        for (int j = 1; j <= std::min(band, k); ++j) a -= l[(size_t)k * b1 + j] * v[k - j];
        v[k] = a / l[(size_t)k * b1];
      }
      for (int k = n - 1; k >= 0; --k) {
        double a = v[k];
        for (int j = 1; j <= band && k + j < n; ++j) a -= l[(size_t)(k + j) * b1 + j] * v[k + j];
        v[k] = a / l[(size_t)k * b1];
      }
      double res = 0.0;
      for (int i = 0; i < samples; ++i) {
        const float* wt = fit.weight.data() + (size_t)i * taps;
        const double* px = v + blurLead_[(size_t)i];
        double a = -blurRow_[(size_t)i];
        for (int t = 0; t < taps; ++t) a += wt[t] * px[t];
        res += a * a;
      }
      blurRes_[s] += res;
    }
  }
  if (++blurLooks_ < kBlurLooks) return;

  int best = 0;
  for (int s = 1; s < kBlurSigmas; ++s) {
    if (blurRes_[s] < blurRes_[best]) best = s;
  }
  // The minimum is broad; a parabola through it and its neighbours places it
  // between the steps.
  double shift = 0.0;
  if (best > 0 && best < kBlurSigmas - 1) {
    const double a = blurRes_[best - 1], b = blurRes_[best], c = blurRes_[best + 1];
    const double d = a - 2.0 * b + c;
    if (d > 0.0) shift = std::clamp(0.5 * (a - c) / d, -0.5, 0.5);
  }
  gridBlur_ = BlurSigma(best, w) + shift * 0.1 * w / 720.0;
  const double rows = (double)kBlurLooks * kBlurRows * samples;
  CAP_LOG("Pixel grid: card blur %.2f samples (%.2f at 720), rms %.2f there, %.2f at 0.3, %.2f at 1.4",
          gridBlur_, gridBlur_ * 720.0 / w, std::sqrt(blurRes_[best] / rows), std::sqrt(blurRes_[0] / rows),
          std::sqrt(blurRes_[kBlurSigmas - 1] / rows));
}

// ---------------------------------------------------------------- grid kernel
//
// The weights SampleNativeGrid rebuilds a console pixel with from an analogue
// source. The model: the console drew flat pixels `period` samples wide, the
// card blurred them with a Gaussian of `sigma` samples, and the dot
// demodulator, when on, took its band out of the luma -- DotDemodDelta's own
// window, which is linear and the same at every position. The least squares
// values of a pixel and four neighbours either side, with a little smoothness
// against noise, are then a weighting of the samples around it. That weighting
// depends on where the pixel starts between two samples, but over sixteen such
// starts it is one curve of the distance from the pixel's centre to within a
// hundredth -- one level of picture, measured on a PAL SNES. Eight knots of that
// curve, 0.4 pixel apart, are what the shader gets.
//
// The card's blur, at 720 samples a line: fitted on a PAL SNES to the raw frames
// directly and again, through the demodulator, to the app's own output; both
// land on 0.7. Through a demodulator at 0.945 the luma comes out as wide as a
// Gaussian of 1.3, which is what the plain average had to live with.
static const double kCardBlur = 0.7;

namespace {

// m x = b for a small dense system, m row major; b becomes x.
bool SolveSmall(double* m, double* b, int n) {
  for (int c = 0; c < n; ++c) {
    int p = c;
    for (int r = c + 1; r < n; ++r) {
      if (std::abs(m[r * n + c]) > std::abs(m[p * n + c])) p = r;
    }
    if (std::abs(m[p * n + c]) < 1e-12) return false;
    if (p != c) {
      for (int k = 0; k < n; ++k) std::swap(m[c * n + k], m[p * n + k]);
      std::swap(b[c], b[p]);
    }
    for (int r = c + 1; r < n; ++r) {
      const double f = m[r * n + c] / m[c * n + c];
      for (int k = c; k < n; ++k) m[r * n + k] -= f * m[c * n + k];
      b[r] -= f * b[c];
    }
  }
  for (int c = n - 1; c >= 0; --c) {
    double s = b[c];
    for (int k = c + 1; k < n; ++k) s -= m[c * n + k] * b[k];
    b[c] = s / m[c * n + c];
  }
  return true;
}

void GridKernel(double period, double sigma, double carrier, double notch, float out[8]) {
  constexpr int kSide = 4, kN = 2 * kSide + 1, kKnots = 8, kStarts = 16;
  constexpr double kPi = 3.141592653589793;
  constexpr double kSmooth = 0.05;
  std::fill(out, out + kKnots, 0.0f);

  // The demodulator as DotDemodDelta runs it: the line, less its carrier band
  // measured around the local mean.
  double demod[25] = {};
  int r = 0;
  if (notch > 0.0) {
    r = std::clamp((int)std::floor((8.2 - notch * 5.9) * carrier * 0.5 + 0.5), 2, 12);
    const double w = 2.0 * kPi / std::max(carrier, 1.5);
    double hann[25] = {}, norm = 0.0, mean = 0.0;
    for (int k = -r; k <= r; ++k) {
      hann[k + 12] = 0.5 + 0.5 * std::cos(kPi * k / (r + 1));
      norm += hann[k + 12];
      mean += hann[k + 12] * std::cos(w * k);
    }
    for (int k = -r; k <= r; ++k) {
      demod[k + 12] = -2.0 / norm * hann[k + 12] * (std::cos(w * k) - mean / norm);
    }
  }
  demod[12] += 1.0;

  const double knot = 0.4 * period;
  const double s2 = std::sqrt(2.0) * sigma;
  double nn[kKnots * kKnots] = {}, nb[kKnots] = {};
  std::vector<double> blur, a, wt;
  for (int st = 0; st < kStarts; ++st) {
    const double x0 = (double)st / kStarts;
    const double centre = x0 + 0.5 * period;
    const int first = (int)std::floor(centre - kKnots * knot);
    const int taps = (int)std::ceil(centre + kKnots * knot) - first + 1;
    const int span = taps + 2 * r;
    // Each pixel blurred by the card at every sample the demodulator reaches,
    // then through the demodulator: one column per unknown pixel.
    blur.assign((size_t)span * kN, 0.0);
    for (int e = 0; e < span; ++e) {
      const double c = first - r + e + 0.5;
      for (int j = 0; j < kN; ++j) {
        const double lo = x0 + (j - kSide) * period;
        blur[(size_t)e * kN + j] =
            0.5 * (std::erf((lo + period - c) / s2) - std::erf((lo - c) / s2));
      }
    }
    a.assign((size_t)taps * kN, 0.0);
    for (int t = 0; t < taps; ++t) {
      for (int k = -r; k <= r; ++k) {
        const double d = demod[k + 12];
        for (int j = 0; j < kN; ++j) a[(size_t)t * kN + j] += d * blur[(size_t)(t + r + k) * kN + j];
      }
    }
    // (A'A + smoothness) z = the middle pixel; its weights are then A z.
    double m[kN * kN] = {}, z[kN] = {};
    for (int i = 0; i < kN; ++i) {
      for (int j = 0; j < kN; ++j) {
        double s = 0.0;
        for (int t = 0; t < taps; ++t) s += a[(size_t)t * kN + i] * a[(size_t)t * kN + j];
        m[i * kN + j] = s;
      }
    }
    for (int i = 0; i + 1 < kN; ++i) {
      m[i * kN + i] += kSmooth;
      m[(i + 1) * kN + i + 1] += kSmooth;
      m[i * kN + i + 1] -= kSmooth;
      m[(i + 1) * kN + i] -= kSmooth;
    }
    z[kSide] = 1.0;
    if (!SolveSmall(m, z, kN)) return;
    wt.assign((size_t)taps, 0.0);
    double sum = 0.0;
    for (int t = 0; t < taps; ++t) {
      for (int j = 0; j < kN; ++j) wt[(size_t)t] += a[(size_t)t * kN + j] * z[j];
      sum += wt[(size_t)t];
    }
    if (std::abs(sum) < 1e-9) return;
    // Into the curve: linear between knots, zero from the eighth on.
    for (int t = 0; t < taps; ++t) {
      const double u = std::abs(first + t + 0.5 - centre) / knot;
      if (u >= kKnots) continue;
      const int i = (int)u;
      const double hi = u - i, lo = 1.0 - hi, w = wt[(size_t)t] / sum;
      nn[i * kKnots + i] += lo * lo;
      nb[i] += lo * w;
      if (i + 1 < kKnots) {
        nn[(i + 1) * kKnots + i + 1] += hi * hi;
        nn[i * kKnots + i + 1] += lo * hi;
        nn[(i + 1) * kKnots + i] += lo * hi;
        nb[i + 1] += hi * w;
      }
    }
  }
  for (int i = 0; i < kKnots; ++i) nn[i * kKnots + i] += 1e-9;
  if (!SolveSmall(nn, nb, kKnots) || nb[0] <= 0.0) return;
  for (int i = 0; i < kKnots; ++i) out[i] = (float)nb[i];
}

}  // namespace

// ---------------------------------------------------------------- signal
//
// A sparse grid of luma samples, compared against itself and against the same
// grid one measurement ago. Two numbers come out: how much contrast the frame
// holds, and how much it changed.
//
// The grid is deliberately coarse and spread with a prime stride, for the same
// reason the level detector uses one -- a stride that divides the row length
// reads a single column and calls it the picture.
static const int kSignalSampleEvery = 6;
static const int kSignalSamples = 2048;
// Below this the frame has no contrast worth the name. Sixteen levels out of
// 255, which is wide enough to cover the noise an analogue decoder puts on a
// muted output and narrow enough that a dim night-time scene still clears it.
static const int kSignalFlatSpan = 16;
// Snow: mean absolute change per sample between two measurements. Two
// independent uniform samples average 85 apart, which is what an open input
// produces; the question is only how close real content can get to that.
//
// A synthetic estimate said 17 and was far too generous. Measured against live
// 1080p60 with a busy animated background, real motion reaches 52 and sits in
// the high forties for seconds at a time -- so the first value tried here, 48,
// had no margin at all and the verdict flipped several times a second.
//
// Sixty-five, because the two errors are not equally bad. Too low and a moving
// picture is declared dead and covered by the idle screen, which is the one
// outcome nobody can work around. Too high and snow goes unrecognised -- and
// then you simply see the snow, which tells you exactly the same thing the idle
// screen would have.
static const int kSignalSnowDelta = 65;
// And it has to be contrasty as well, so a hard cut between two flat colours
// cannot be mistaken for it.
static const int kSignalSnowSpan = 96;

void VideoRenderer::AnalyzeSignal(const FrameView& frame) {
  if (++signalFramesSeen_ % kSignalSampleEvery != 0) return;

  size_t offset = 0, step = 1;
  if (!LumaLayout(&offset, &step)) return;
  const size_t span = (size_t)source_.width * step * (size_t)source_.height;
  if (span > frame.size || span <= offset + step) return;

  const size_t count = (span - offset) / step;
  size_t stride = count / (size_t)kSignalSamples;
  if (stride < 1) stride = 1;
  if (stride % 2 == 0) ++stride;

  std::vector<uint8_t> now;
  now.reserve((size_t)kSignalSamples);
  int lo = 255, hi = 0;
  for (size_t i = 0; i < count && now.size() < (size_t)kSignalSamples; i += stride) {
    const uint8_t v = frame.data[offset + i * step];
    now.push_back(v);
    if (v < lo) lo = v;
    if (v > hi) hi = v;
  }
  if (now.empty()) return;

  // Only comparable against a grid of the same shape. A format change resizes
  // it, and then this measurement simply starts over.
  int delta = -1;
  if (signalPrev_.size() == now.size()) {
    uint64_t sum = 0;
    for (size_t i = 0; i < now.size(); ++i) {
      const int d = (int)now[i] - (int)signalPrev_[i];
      sum += (uint64_t)(d < 0 ? -d : d);
    }
    delta = (int)(sum / now.size());
  }
  signalPrev_.swap(now);
  if (delta < 0) return;  // nothing to compare against yet

  const int spread = hi - lo;
  SignalVerdict verdict;
  if (spread < kSignalFlatSpan) {
    verdict = SignalVerdict::Flat;
  } else if (delta >= kSignalSnowDelta && spread >= kSignalSnowSpan) {
    verdict = SignalVerdict::Snow;
  } else {
    verdict = SignalVerdict::Picture;
  }

  if (verdict != signalVerdict_) {
    signalVerdict_ = verdict;
    signalSinceTick_ = TickMilliseconds();
    if (signalSinceTick_ == 0) signalSinceTick_ = 1;  // 0 means "never measured"
    CAP_LOG("Signal: %s (spread %d, change %d)",
            verdict == SignalVerdict::Picture ? "picture"
            : verdict == SignalVerdict::Snow  ? "snow"
                                              : "flat",
            spread, delta);
  }
}

double VideoRenderer::signalHeldSeconds() const {
  if (signalSinceTick_ == 0) return 0.0;
  // Unsigned subtraction, so the wrap after seven weeks of uptime costs one
  // wrong reading rather than a negative age.
  const uint32_t elapsed = TickMilliseconds() - signalSinceTick_;
  return (double)elapsed / 1000.0;
}

bool VideoRenderer::contentBounds(int* left, int* top, int* right, int* bottom) const {
  if (!boundsValid_) return false;
  if (left) *left = boundsL_;
  if (top) *top = boundsT_;
  if (right) *right = boundsR_;
  if (bottom) *bottom = boundsB_;
  return true;
}

void VideoRenderer::AnalyzeInterlace(const FrameView& frame) {
  // Both of these are structural, not momentary: once seen there is no reason to
  // keep asking. Only a plain "progressive" stays open, because that one can be
  // nothing more than a picture that happened to be standing still.
  if (interlaceVerdict_ == InterlaceVerdict::Interlaced) return;
  if (++combFramesSeen_ % kCombSampleEvery != 0) return;

  const int w = source_.width;
  const int h = source_.height;
  if (w < 16 || h < 16) return;

  // Only the luma plane is looked at: chroma is subsampled vertically on half
  // these formats, which would blur the very thing being measured away.
  size_t offset = 0, step = 1;
  if (!LumaLayout(&offset, &step)) return;
  const size_t pitch = (size_t)w * step;
  if (pitch * (size_t)h > frame.size) return;

  // Every other row, so each sample straddles one line of each field, and a
  // column every few pixels -- 64 across the width is plenty and keeps this off
  // the profile entirely.
  const int stepX = w / 64 > 0 ? w / 64 : 1;
  uint64_t hits = 0;
  uint64_t raised = 0;
  uint64_t samples = 0;
  uint64_t inner = 0;
  uint64_t outer = 0;
  uint64_t pairs = 0;
  uint32_t tileHits[kCombTilesX * kCombTilesY] = {};
  uint32_t tileSamples[kCombTilesX * kCombTilesY] = {};
  // y is odd throughout, so rowA/rowM are the two rows of one pair and rowM/rowB
  // straddle the boundary to the next -- which is what makes both tests fall out
  // of the same three reads.
  for (int y = 1; y + 1 < h; y += 2) {
    const uint8_t* rowA = frame.data + offset + (size_t)(y - 1) * pitch;
    const uint8_t* rowM = rowA + pitch;
    const uint8_t* rowB = rowM + pitch;
    const int tileRow = y * kCombTilesY / h;
    for (int x = 0; x < w; x += stepX) {
      const int tile = tileRow * kCombTilesX + x * kCombTilesX / w;
      const size_t at = (size_t)x * step;
      const int la = rowA[at];
      const int lm = rowM[at];
      const int lb = rowB[at];

      // Positive exactly when the middle line lies outside the range the other
      // two span, and near zero on a smooth gradient. Vertical detail that is
      // genuinely in the picture raises the bar, so a finely striped but static
      // image is not read as combing.
      const int comb = (lm - la) * (lm - lb);
      const int detail = la > lb ? la - lb : lb - la;
      if (detail > kPairEdge && comb <= kPairStill) {
        inner += (uint64_t)(la > lm ? la - lm : lm - la);
        outer += (uint64_t)(lm > lb ? lm - lb : lb - lm);
        ++pairs;
      }
      if (comb > 900 + detail * 12) {
        ++hits;
        if (lm > la) ++raised;
        ++tileHits[tile];
      }
      ++samples;
      ++tileSamples[tile];
    }
  }
  if (samples == 0) return;

  double tileWorst = 0.0;
  for (int i = 0; i < kCombTilesX * kCombTilesY; ++i) {
    if (tileSamples[i] < (uint32_t)kCombTileMinSamples) continue;
    const double f = (double)tileHits[i] / (double)tileSamples[i];
    if (f > tileWorst) tileWorst = f;
  }
  // Judged per frame. Combing lives where something moved, so it is concentrated
  // in the few frames that had movement in them; spreading those hits across a
  // window full of still ones is how a real interlaced source gets called
  // progressive.
  const double frameFraction = (double)hits / (double)samples;
  const bool wholeFrame = frameFraction > kCombThreshold;
  // Measured either way, acted on only where the assumption behind it holds --
  // see SetAnalogueSource in the header for why that is the analogue input.
  const bool oneTile = analogueSource_ && tileWorst > kCombTileThreshold;
  const uint64_t fewer = raised < hits - raised ? raised : hits - raised;
  const bool oneSided = fewer * kCombSignShare < hits;
  if ((wholeFrame || oneTile) && oneSided) ++combOneSided_;
  if ((wholeFrame || oneTile) && !oneSided) ++combFrameHits_;
  if (oneTile && !wholeFrame && !oneSided) ++combTileOnly_;
  ++combFramesAnalysed_;

  // Only ever read back in the log line, where they turn "it did not trip" into
  // "it did not trip, and here is by how far" -- the difference between a
  // threshold one can check against reality and one that is a guess.
  if (frameFraction > combFrameBest_) combFrameBest_ = frameFraction;
  if (tileWorst > combTileBest_) combTileBest_ = tileWorst;

  combHits_ += hits;
  combSamples_ += samples;
  pairInner_ += inner;
  pairOuter_ += outer;
  pairSamples_ += pairs;

  if (combFramesAnalysed_ < kCombFramesWanted || combSamples_ == 0) return;

  // Either phase counts: which of the two rows of a pair comes first is a
  // property of where the capture happens to have started, not of the signal.
  const uint64_t lo = pairInner_ < pairOuter_ ? pairInner_ : pairOuter_;
  const uint64_t hi = pairInner_ < pairOuter_ ? pairOuter_ : pairInner_;
  const double pairRatio = hi > 0 ? (double)lo / (double)hi : 1.0;
  const bool pairsKnown = pairSamples_ >= kPairMinSamples;

  // Ein Zeilenmuster im Bild (siehe kCombSignShare) taeuscht auch die
  // Zeilenpaare: die abgedunkelte Zeile eines Paars sieht neben einer Kante aus
  // wie die Nachbarzeile, und Scanlines lasen sich in der Messung als 240p.
  // Kaemmen mehr Bilder einseitig als beidseitig, zaehlt "deckungsgleich" nicht.
  const bool linePattern =
      combOneSided_ >= kCombFramesNeeded && combOneSided_ > combFrameHits_;
  const bool looksDoubled = pairsKnown && pairRatio < kPairCoSited && !linePattern;
  const bool looksWoven = pairsKnown && pairRatio > kPairWoven;
  const bool looksCombed = combFrameHits_ >= kCombFramesNeeded;

  // Was die Bildrate dazu sagt -- gefragt, bevor die Messung etwas festschreibt,
  // damit im Log nicht "interlaced" steht, was gleich darauf ueberstimmt wird,
  // und damit `coSitedFields_` nicht auf einer Annahme laeuft, die nicht traegt.
  //
  // Der Medientyp schlaegt die Rate: sagt er selbst "interlaced", ist nichts zu
  // ueberstimmen. Unter 720 Zeilen redet sie gar nicht erst mit.
  //
  // Steht die Messung des Sinks noch aus, wird nicht durchgewunken, sondern
  // gewartet. Sie braucht eine Sekunde, ein Kammfenster bei 60 Hz genauso, und
  // beide Uhren fangen beim Formatwechsel bei null an: ohne dieses Warten
  // entschiede ein Wettlauf darueber, ob das Veto zum ersten Fenster schon
  // greift -- und "interlaced" rastet fuer die ganze Sitzung ein. Ein Fenster
  // zu warten kostet nichts, denn bei einer echten Halbbildquelle kommen 25 bis
  // 30 Bilder in der Sekunde an, das Fenster dauert dort zwei Sekunden, und die
  // Rate steht laengst.
  const bool rateMayRule = !source_.interlaced && h >= kRateVetoMinHeight;
  const bool rateKnown = frameRateHint_ > 1.0;
  const bool rateRulesOut = rateMayRule && rateKnown && frameRateHint_ >= kRateVetoMinFps;
  const bool rateNotYetIn = rateMayRule && !rateKnown;
  const bool mayLatch = !rateRulesOut && !rateNotYetIn;

  if (looksDoubled && mayLatch) {
    coSitedFields_ = true;
    // Measured in buffer order, used in picture order. Those differ for the
    // bottom-up layouts, but only by a mirror, and mirroring an even number of
    // rows maps a pair starting on an even row to a pair starting on an even
    // row. Capture heights are even, so the phase carries over unchanged.
    coSitedPhase_ = pairInner_ < pairOuter_ ? 0 : 1;
    interlaceVerdict_ = InterlaceVerdict::Interlaced;
    CAP_LOG("Interlacing check: yes, fields co-sited, 240p/288p source (line pairs %.2f over %llu "
            "edges, phase %d)",
            pairRatio, (unsigned long long)pairSamples_, coSitedPhase_);
    return;
  }

  // Siehe kFieldPairMaxFps: hier sagt das Format "Halbbilder", und die
  // Zeilenpaare sagen, dass sie versetzt liegen. Bewegung braucht es dafuer nicht.
  const bool fieldsByFormat = analogueSource_ && h < kRateVetoMinHeight && rateKnown &&
                              frameRateHint_ < kFieldPairMaxFps;
  if (looksWoven && fieldsByFormat) {
    interlaceVerdict_ = InterlaceVerdict::Interlaced;
    CAP_LOG("Interlacing check: yes, analogue fields at %.1f frames/s, offset (line pairs %.2f "
            "over %llu edges)",
            frameRateHint_, pairRatio, (unsigned long long)pairSamples_);
    return;
  }

  // Ohne diesen Zusatz liest sich eine Zeile mit dreissig Prozent in einer
  // Kachel und dem Urteil "nein" wie ein Fehler. Der Kachelwert wird immer
  // gemessen, auch wo er nichts entscheiden darf.
  const char* tileNote = analogueSource_ ? "" : ", tile path off (digital source)";

  // Liegen die Zeilenpaare eines Analogbilds zwischen beiden Antworten, wartet
  // auch die Kammpruefung: ein bewegtes 240p kaemmt genauso wie 480i, und ihr
  // "ja" rastete fuer die Sitzung als 480i ein. Das naechste Fenster fragt neu.
  const bool pairsUndecided = analogueSource_ && pairsKnown && !looksWoven;

  if (looksCombed && mayLatch && !pairsUndecided) {
    interlaceVerdict_ = InterlaceVerdict::Interlaced;
    CAP_LOG("Interlacing check: yes (%d of %d frames with combing, %d of them only in single "
            "tiles; at most %.1f%% of the frame, %.1f%% of a tile%s)",
            combFrameHits_, combFramesAnalysed_, combTileOnly_, combFrameBest_ * 100.0,
            combTileBest_ * 100.0, tileNote);
    return;
  }

  // Nothing found this time. Say so once, then start a fresh window and keep
  // watching: a picture that was standing still proves nothing, and the next
  // window is only a second or two away.
  //
  // Solange die Rate noch aussteht, wird auch das nicht gesagt: ein "nein",
  // das eine Sekunde spaeter ein "ja" werden kann, ist keine Auskunft.
  const bool rateVetoed = rateRulesOut && (looksCombed || looksDoubled);

  // Dass die Rate etwas verworfen hat, ist eine andere Nachricht als "nichts
  // gefunden", und sie haengt deshalb nicht am Urteil, sondern wird einmal je
  // Format gesagt. Sonst faellt sie genau in den haeufigen Fall, in dem das
  // erste Fenster noch auf ein stehendes Bild sah: das Urteil steht dann schon
  // auf "nein", und jedes spaetere Veto -- das eigentliche Ereignis -- waere
  // stumm.
  if (rateVetoed && !rateVetoLogged_) {
    rateVetoLogged_ = true;
    CAP_LOG("Interlacing check: no, the frame rate rules out fields (%.1f frames/s at %d lines; "
            "measured %d of %d frames with combing, at most %.1f%% of the frame and %.1f%% of a "
            "tile, line pairs %.2f)",
            frameRateHint_, h, combFrameHits_, combFramesAnalysed_, combFrameBest_ * 100.0,
            combTileBest_ * 100.0, pairRatio);
  }

  if (interlaceVerdict_ == InterlaceVerdict::Pending && !rateNotYetIn) {
    interlaceVerdict_ = InterlaceVerdict::Progressive;
    // Gekaemmt, aber die Zeilenpaare liessen offen, ob 480i oder bewegtes 240p:
    // ohne den Grund liest sich "nein (20 von 20 gekaemmt)" wie ein Fehler.
    if (looksCombed && pairsUndecided && mayLatch) {
      CAP_LOG("Interlacing check: not yet (%d of %d frames with combing, but line pairs %.2f over "
              "%llu edges say neither offset nor co-sited; asking again)",
              combFrameHits_, combFramesAnalysed_, pairRatio, (unsigned long long)pairSamples_);
    } else if (!rateVetoed) {
      CAP_LOG("Interlacing check: no (%d of %d frames with combing, %d more combed one way only; "
              "at most %.1f%% of the frame and %.1f%% of a tile%s, line pairs %.2f over %llu "
              "edges)",
              combFrameHits_, combFramesAnalysed_, combOneSided_, combFrameBest_ * 100.0,
              combTileBest_ * 100.0, tileNote, pairRatio, (unsigned long long)pairSamples_);
    }
  }
  combFramesSeen_ = 0;
  combFrameHits_ = 0;
  combFramesAnalysed_ = 0;
  combTileOnly_ = 0;
  combOneSided_ = 0;
  combSamples_ = 0;
  combHits_ = 0;
  combFrameBest_ = 0.0;
  combTileBest_ = 0.0;
  pairInner_ = 0;
  pairOuter_ = 0;
  pairSamples_ = 0;
}

// Der Kriechzyklus, siehe crawlCycle() im Header.
//
// Gemessen wird das, was der zeitliche Filter wegmitteln soll: der Rest des
// Farbtraegers im Luma, an ruhenden Stellen, ueber mehrere Bilder. An jeder
// Stelle des Rasters wird die Zeile ueber gut zwei Traegerperioden gegen Kosinus
// und Sinus des Traegers gefaltet. Das gibt einen Zeiger, dessen Laenge sagt, wie
// viel Traeger dort steht, und dessen Richtung, in welcher Phase.
//
// Verglichen werden dann nicht die Richtungen, sondern Abstaende: wie weit der
// Zeiger eines Bildes von dem vor einem, zwei, drei und vier Bildern entfernt
// liegt. Die Richtung allein taugt bei PAL nicht, dort drehen U und V
// gegenlaeufig, und an einer Stelle steht eine Mischung aus beiden. Die
// Abstaende sind davon unberuehrt, weil beide um denselben Betrag drehen. Was
// vom Bild selbst im Traegerband liegt, steht still und faellt in der Differenz
// heraus, und Rauschen legt auf alle vier Abstaende denselben Sockel.
//
// Uebrig bleibt ein Profil, und jeder Zyklus hat seins: bei zwei Bildern sind
// die Abstaende eins und drei gross und zwei und vier null, bei dreien ist nur
// drei null, bei vieren sind eins und drei halb so gross wie zwei und vier null.
// Das gemessene PAL-Signal mit 1,91, 2,62, 1,90 und 0,78 ist das dritte, mit
// dem Rauschsockel darunter.
//
// Ruhend heisst zweierlei. Der Mittelwert der Stelle darf sich ueber die
// letzten fuenf Bilder kaum bewegen; das faengt alles, was mit Kanten durchs
// Bild zieht. Feines Muster im Traegerband, das scrollt, sieht der Mittelwert
// aber nicht, und es dreht den Zeiger genau so, wie das Kriechen es tut: ein
// Bild, das um zwei Punkte je Bild scrollt, sah hier wie ein Zyklus aus drei
// aus. Dagegen hilft, dass zwei, drei und vier alle in zwoelf aufgehen. Nach
// zwoelf Bildern steht das Kriechen wieder genau so da wie jetzt, und ein
// Zeiger, der dann woanders steht, hat sich mit dem Bild bewegt. Solche Stellen
// fallen heraus. Der Massstab ist der Median aller ruhenden Stellen dieses
// Bildes, weil niemand weiss, wie stark die Quelle rauscht. Bewegt sich mehr
// als die Haelfte, taugt der Median nicht mehr -- dann bleibt aber der Abstand
// ueber zwoelf Bilder in der Summe gross, und das passt zu keinem Zyklus, denn
// bei jedem ist er so klein wie der kleinste der vier.
//
// Was sich so bewegt, dass es nach zwei, drei oder vier Bildern genau wieder
// gleich aussieht, ist vom Kriechen nicht zu unterscheiden, von keinem Test,
// der nur die Zeit ansieht. Ist es ein Teil des Bildes, verzieht es das Profil,
// und kein Zyklus passt. Falsch wird das Urteil erst, wenn es den groessten Teil
// der ruhenden Flaeche ausmacht, und das zwei Fenster lang, gut drei Sekunden.
//
// Gezaehlt wird nach der Nummer, die die Aufnahme jedem Bild gibt. Ein Bild,
// das die Anzeige uebersprungen hat, fehlt hier, und jedes Bild, das eins der
// fehlenden fuer seine Abstaende braucht, wird nicht gemessen. Eine Anzeige,
// die oft Bilder auslaesst, verlaengert also die Messung, aber sie verdirbt
// kein Profil.
//
// Je Bild 1280 Stellen zu je neun Abgriffen bei PAL, rund 35 000
// Multiplikationen und ein Median ueber hoechstens 1280 Zahlen, unter Linux
// gemessen gut 45 Mikrosekunden. Das ist wenig, aber es kommt in jedem Bild,
// und im Bildpfad waere es Latenz. Deshalb ist die Messung zweigeteilt:
// SampleCrawl in UploadFrame kopiert nur die Bytes unter den Fenstern heraus,
// je Stelle ein Stueck am Block, gleich nach dem Hochladen, solange das Bild
// noch im Cache liegt -- unter Linux gut fuenf Mikrosekunden statt gut
// vierzig. AnalyzeCrawl rechnet nach dem Present.
static const int kCrawlLags = 4;
// Zwei, drei und vier gehen in zwoelf auf, siehe oben.
static const int kCrawlRecur = 12;
static const int kCrawlDepth = kCrawlRecur + 1;
static const int kCrawlSitesX = 40;
static const int kCrawlSitesY = 32;
// Hundert Bilder sind zwei Sekunden bei PAL, gut anderthalb bei NTSC.
static const int kCrawlWindow = 100;
// Eine Stelle gilt als ruhend, wenn ihr Mittelwert ueber alle fuenf Bilder um
// hoechstens so viele Stufen schwankt. Der Mittelwert sieht den Traeger kaum
// (das Fenster laesst von ihm unter zwei Prozent durch), eine Bewegung aber
// sofort. Rauschen der Karte bleibt deutlich darunter.
static const float kCrawlStillSpan = 5.0f;
// Eine Stelle, deren Zeiger nach zwoelf Bildern weiter als das so Vielfache des
// Medians (im Quadrat) von dem jetzigen entfernt liegt, hat sich bewegt. Ist es
// nur Rauschen, verteilt sich das Quadrat exponentiell; sechsmal der Median ist
// gut viermal der Mittelwert und laesst so 98 Prozent der ruhenden Stellen
// durch. Unter einer Stufe Abstand bewegt sich nichts, auch wenn der Median bei
// einer sehr sauberen Quelle noch kleiner ist.
static const float kCrawlRecurSpread = 6.0f;
static const float kCrawlRecurFloor = 1.0f;
// Weniger ruhende Stellen im Fenster, und es sagt nichts: ein Spiel, das gerade
// scrollt, soll nicht mit einer Handvoll Zufallstreffern abstimmen.
static const uint64_t kCrawlMinStill = 4000;
// Der groesste Abstand muss den kleinsten um so viel uebertreffen, sonst ist da
// nur Rauschen, etwa auf einem grauen Bild, das keinen Traeger hat.
static const double kCrawlContrast = 1.3;
// Wie weit das normierte Profil von der Vorlage abweichen darf, als Summe der
// Quadrate ueber die Abstaende. Die Vorlagen liegen so gemessen mindestens 1,5
// auseinander, und das gemessene PAL-Signal weicht um 0,001 von seiner ab. Ein
// Muster, das ueber das ganze Bild scrollt und dessen Takt zufaellig einem
// Zyklus nahekommt, passte im Versuch mit 0,07 bis 0,24; das schliesst 0,1
// aus und laesst einem Bild, in dem sich hier und da etwas bewegt, noch Luft.
static const double kCrawlFitMax = 0.1;
// Der Abstand ueber zwoelf Bilder zaehlt in der Abweichung vierfach. Bei echtem
// Kriechen ist er fuer jeden Zyklus so klein wie der kleinste der vier, und ein
// solches Muster verraet sich oft nur an ihm.
static const double kCrawlRecurWeight = 4.0;
// Ausserhalb davon ist die Periode keine, die ein Traeger in diesem Bild haben
// kann: unter 2,5 Abtastungen gibt es keinen sauberen Zeiger mehr, und ueber
// acht liegt eine Karte, die weit mehr als 720 Punkte je Zeile abtastet.
static const float kCrawlPeriodMin = 2.5f;
static const float kCrawlPeriodMax = 8.0f;

// Die Profile, normiert auf 0 fuer den kleinsten und 1 fuer den groessten der
// Abstaende eins bis vier, fuer einen Zyklus aus zwei, drei und vier Bildern.
// Der fuenfte Wert ist der Abstand ueber zwoelf Bilder, bei allen dreien 0.
static const double kCrawlTemplates[3][kCrawlLags + 1] = {
    {1.0, 0.0, 1.0, 0.0, 0.0},
    {1.0, 1.0, 0.0, 1.0, 0.0},
    {0.5, 1.0, 0.5, 0.0, 0.0},
};

void VideoRenderer::ResetCrawl() {
  crawlCycle_ = 0;
  crawlCandidate_ = 0;
  crawlLogged_ = -1;
  crawlWidth_ = 0;
  crawlHeight_ = 0;
  crawlPeriod_ = 0.0f;
  crawlStep_ = 0;
  crawlReach_ = 0;
  crawlSiteX_.clear();
  crawlSiteY_.clear();
  crawlTapW_.clear();
  crawlTapC_.clear();
  crawlTapS_.clear();
  crawlSumW_ = crawlSumC_ = crawlSumS_ = 0.0f;
  crawlRing_.clear();
  crawlRingSequence_.clear();
  crawlLastSequence_ = 0;
  crawlPending_.clear();
  crawlPendingSequence_ = 0;
  crawlScratch_.clear();
  crawlRecur_.clear();
  crawlFrames_ = 0;
  crawlStill_ = 0;
  for (double& d : crawlDiff_) d = 0.0;
}

void VideoRenderer::SampleCrawl(const FrameView& frame) {
  if (!crawlWanted_ || !analogueSource_) return;

  const int w = source_.width;
  const int h = source_.height;
  const float period = effectiveCarrierPeriod();
  if (w < 64 || h < 32 || !(period >= kCrawlPeriodMin && period <= kCrawlPeriodMax)) return;
  size_t offset = 0, step = 1;
  if (!LumaLayout(&offset, &step)) return;
  if ((size_t)w * step * (size_t)h > frame.size) return;

  if (w != crawlWidth_ || h != crawlHeight_ || period != crawlPeriod_ || step != crawlStep_) {
    ResetCrawl();
    crawlWidth_ = w;
    crawlHeight_ = h;
    crawlPeriod_ = period;
    crawlStep_ = step;
    // Ein Hann-Fenster ueber gut zwei Perioden. Ohne Fenster wuerde jede Kante
    // am Rand des Ausschnitts als Traeger mitgezaehlt.
    const int reach = (int)std::ceil(period);
    crawlReach_ = reach;
    const double pi = 3.14159265358979;
    const double omega = 2.0 * pi / (double)period;
    for (int k = -reach; k <= reach; ++k) {
      const double win = 0.5 + 0.5 * std::cos(pi * k / (double)(reach + 1));
      crawlTapW_.push_back((float)win);
      crawlTapC_.push_back((float)(win * std::cos(omega * k)));
      crawlTapS_.push_back((float)(win * std::sin(omega * k)));
      crawlSumW_ += crawlTapW_.back();
      crawlSumC_ += crawlTapC_.back();
      crawlSumS_ += crawlTapS_.back();
    }
    // Ein Sechzehntel Rand an jeder Seite, wie bei den anderen Messungen: dort
    // liegen Austastung und Ueberabtastung, und beides steht still, ohne dass
    // ein Traeger darin waere. Die Zeilen wechseln die Paritaet, damit beide
    // Halbbilder gleich oft gefragt werden.
    const int x0 = reach + w / 16;
    const int x1 = w - reach - w / 16;
    const int y0 = h / 16;
    const int y1 = h - h / 16;
    for (int j = 0; j < kCrawlSitesY; ++j) {
      const int band = y0 + (int)((int64_t)(y1 - y0) * (2 * j + 1) / (2 * kCrawlSitesY));
      for (int i = 0; i < kCrawlSitesX; ++i) {
        int row = (band & ~1) | ((i + j) & 1);
        if (row >= h) row = h - 1;
        crawlSiteX_.push_back(x0 + (int)((int64_t)(x1 - x0) * (2 * i + 1) / (2 * kCrawlSitesX)));
        crawlSiteY_.push_back(row);
      }
    }
    crawlRing_.assign((size_t)kCrawlDepth * crawlSiteX_.size() * 3, 0.0f);
    crawlRingSequence_.assign((size_t)kCrawlDepth, 0);
    crawlPending_.assign(crawlSiteX_.size() * ((size_t)(2 * reach) * step + 1), 0);
    crawlScratch_.reserve(crawlSiteX_.size());
    crawlRecur_.reserve(crawlSiteX_.size());
  }

  // Dasselbe Bild zweimal ist kein Bild Abstand, und ein fehlendes dazwischen
  // macht aus einem Abstand von eins einen von zwei. Deshalb liegt jedes Bild
  // auf dem Platz seiner Nummer, und gemessen wird nur, wenn die Bilder, die
  // es braucht, mit genau ihrer Nummer da sind. Ohne Nummer wird selbst
  // gezaehlt; faengt die Zaehlung von vorn an, ist der Verlauf ungueltig.
  const uint64_t sequence = frame.sequence != 0 ? frame.sequence : crawlLastSequence_ + 1;
  if (sequence == crawlLastSequence_) return;
  if (sequence < crawlLastSequence_) {
    std::fill(crawlRingSequence_.begin(), crawlRingSequence_.end(), (uint64_t)0);
  }
  crawlLastSequence_ = sequence;

  // Ein abgelegtes Bild, das noch niemand ausgewertet hat, wird ueberschrieben.
  // Das fehlt dann wie ein uebersprungenes, siehe oben.
  const size_t sites = crawlSiteX_.size();
  const size_t span = (size_t)(2 * crawlReach_) * step + 1;
  for (size_t s = 0; s < sites; ++s) {
    const uint8_t* p = frame.data + offset +
                       ((size_t)crawlSiteY_[s] * (size_t)w + (size_t)(crawlSiteX_[s] - crawlReach_)) * step;
    memcpy(crawlPending_.data() + s * span, p, span);
  }
  crawlPendingSequence_ = sequence;
}

void VideoRenderer::AnalyzeAfterPresent() {
  if (analysisPending_) {
    analysisPending_ = false;
    AnalyzeLevels(analysisFrame_);
    AnalyzeInterlace(analysisFrame_);
    AnalyzeContentBounds(analysisFrame_);
    AnalyzePixelGrid(analysisFrame_);
    AnalyzeSignal(analysisFrame_);
    AnalyzeChroma(analysisFrame_);
  }
  AnalyzeCrawl();
}

void VideoRenderer::AnalyzeCrawl() {
  const uint64_t sequence = crawlPendingSequence_;
  if (sequence == 0) return;
  crawlPendingSequence_ = 0;

  const size_t sites = crawlSiteX_.size();
  const int taps = 2 * crawlReach_ + 1;
  const size_t step = crawlStep_;
  const size_t span = (size_t)(taps - 1) * step + 1;
  const size_t now = (size_t)(sequence % (uint64_t)kCrawlDepth);
  crawlRingSequence_[now] = sequence;
  float* slot = crawlRing_.data() + now * sites * 3;
  for (size_t s = 0; s < sites; ++s) {
    const uint8_t* p = crawlPending_.data() + s * span;
    float sw = 0.0f, sc = 0.0f, ss = 0.0f;
    for (int t = 0; t < taps; ++t) {
      const float v = (float)p[(size_t)t * step];
      sw += crawlTapW_[(size_t)t] * v;
      sc += crawlTapC_[(size_t)t] * v;
      ss += crawlTapS_[(size_t)t] * v;
    }
    // Der Gleichanteil faellt vor dem Vergleich heraus. Das Fenster laesst von
    // ihm einen kleinen Rest im Traegerband, und der wuerde sonst jeden
    // Helligkeitsunterschied zwischen zwei Bildern als Traeger zaehlen.
    const float mean = sw / crawlSumW_;
    slot[s * 3 + 0] = sc - mean * crawlSumC_;
    slot[s * 3 + 1] = ss - mean * crawlSumS_;
    slot[s * 3 + 2] = mean;
  }
  // past[0..3] liegen eins bis vier Bilder zurueck, past[4] zwoelf.
  const float* past[kCrawlLags + 1];
  for (int k = 0; k <= kCrawlLags; ++k) {
    const uint64_t back = k < kCrawlLags ? (uint64_t)(k + 1) : (uint64_t)kCrawlRecur;
    if (sequence <= back) return;
    const size_t at = (size_t)((sequence - back) % (uint64_t)kCrawlDepth);
    if (crawlRingSequence_[at] != sequence - back) return;
    past[k] = crawlRing_.data() + at * sites * 3;
  }

  // Erst der Mittelwert, dann der Median der Abstaende ueber zwoelf Bilder an
  // den Stellen, die er durchlaesst. Die Stellen, die schon am Mittelwert
  // scheitern, bleiben mit -1 markiert.
  crawlScratch_.assign(sites, -1.0f);
  std::vector<float>& recur = crawlRecur_;
  recur.clear();
  for (size_t s = 0; s < sites; ++s) {
    const float* z = slot + s * 3;
    float lo = z[2], hi = z[2];
    for (int k = 0; k < kCrawlLags; ++k) {
      const float m = past[k][s * 3 + 2];
      lo = m < lo ? m : lo;
      hi = m > hi ? m : hi;
    }
    if (hi - lo > kCrawlStillSpan) continue;
    const float dr = z[0] - past[kCrawlLags][s * 3 + 0];
    const float di = z[1] - past[kCrawlLags][s * 3 + 1];
    crawlScratch_[s] = dr * dr + di * di;
    recur.push_back(crawlScratch_[s]);
  }
  if (recur.empty()) return;
  std::nth_element(recur.begin(), recur.begin() + recur.size() / 2, recur.end());
  // Eine Stufe Amplitude ist ein Zeiger von der halben Fenstersumme.
  const float least = kCrawlRecurFloor * crawlSumW_ * 0.5f;
  const float limit = std::max(recur[recur.size() / 2] * kCrawlRecurSpread, least * least);

  double diff[kCrawlLags + 1] = {};
  uint64_t still = 0;
  for (size_t s = 0; s < sites; ++s) {
    const float e = crawlScratch_[s];
    if (e < 0.0f || e > limit) continue;
    const float* z = slot + s * 3;
    for (int k = 0; k < kCrawlLags; ++k) {
      const float dr = z[0] - past[k][s * 3 + 0];
      const float di = z[1] - past[k][s * 3 + 1];
      diff[k] += (double)(dr * dr + di * di);
    }
    diff[kCrawlLags] += (double)e;
    ++still;
  }
  for (int k = 0; k <= kCrawlLags; ++k) crawlDiff_[k] += diff[k];
  crawlStill_ += still;

  if (++crawlFrames_ < kCrawlWindow) return;
  JudgeCrawl();
  crawlFrames_ = 0;
  crawlStill_ = 0;
  for (double& d : crawlDiff_) d = 0.0;
}

void VideoRenderer::JudgeCrawl() {
  // Die Abstaende in Stufen, fuers Log: der Zeiger einer Sinuswelle der
  // Amplitude A ist A mal die halbe Fenstersumme lang. d[4] ist der ueber
  // zwoelf Bilder; er geht in die Vorlage ein, aber nicht in die Normierung.
  double level[kCrawlLags + 1] = {};
  double d[kCrawlLags + 1] = {};
  const char* why = nullptr;
  int verdict = 0;
  double fit = 0.0;
  if (crawlStill_ < kCrawlMinStill) {
    why = "too little still picture";
  } else {
    double lo = 0.0, hi = 0.0;
    for (int k = 0; k <= kCrawlLags; ++k) {
      d[k] = crawlDiff_[k] / (double)crawlStill_;
      level[k] = std::sqrt(d[k]) * 2.0 / (double)crawlSumW_;
      if (k == kCrawlLags) break;
      lo = k == 0 || d[k] < lo ? d[k] : lo;
      hi = k == 0 || d[k] > hi ? d[k] : hi;
    }
    if (!(hi > lo * kCrawlContrast)) {
      why = "no crawl above the noise";
    } else {
      double best = 0.0;
      int bestCycle = 0;
      for (int c = 0; c < 3; ++c) {
        double err = 0.0;
        for (int k = 0; k <= kCrawlLags; ++k) {
          const double e = (d[k] - lo) / (hi - lo) - kCrawlTemplates[c][k];
          err += e * e * (k == kCrawlLags ? kCrawlRecurWeight : 1.0);
        }
        if (bestCycle == 0 || err < best) {
          best = err;
          bestCycle = c + 2;
        }
      }
      fit = best;
      if (best <= kCrawlFitMax) {
        verdict = bestCycle;
      } else {
        why = "no cycle fits";
      }
    }
  }

  // Ins Log kommt ein Fenster, wenn es etwas anderes sagt als das letzte, das
  // dort steht. Ohne Urteil nur einmal: ein Spiel, das zwischen Stillstand und
  // Bewegung wechselt, wuerde sonst alle zwei Sekunden eine Zeile schreiben.
  if (verdict != 0 && verdict != crawlLogged_) {
    CAP_LOG("Crawl cycle measured: %d frames (differences %.2f %.2f %.2f %.2f %.2f at 1..4 and "
            "12 frames apart, fit %.3f, %llu still samples)",
            verdict, level[0], level[1], level[2], level[3], level[4], fit,
            (unsigned long long)crawlStill_);
    crawlLogged_ = verdict;
  } else if (verdict == 0 && crawlLogged_ == -1) {
    if (crawlStill_ < kCrawlMinStill) {
      CAP_LOG("Crawl cycle not measured yet: %s (%llu still samples)", why,
              (unsigned long long)crawlStill_);
    } else {
      CAP_LOG("Crawl cycle not measured yet: %s (differences %.2f %.2f %.2f %.2f %.2f at 1..4 "
              "and 12 frames apart, fit %.3f)",
              why, level[0], level[1], level[2], level[3], level[4], fit);
    }
    crawlLogged_ = 0;
  }

  // Uebernommen wird ein Zyklus erst, wenn zwei Fenster mit Urteil hintereinander
  // dasselbe sagen. Fenster ohne Urteil zaehlen nicht dagegen: dass gerade
  // alles in Bewegung war, sagt nichts ueber den Traeger.
  if (verdict == 0) return;
  if (verdict == crawlCandidate_ && verdict != crawlCycle_) {
    if (crawlCycle_ == 0 && verdict == 4) {
      CAP_LOG("Crawl cycle: the temporal filter keeps averaging 4 frames, now as measured");
    } else if (crawlCycle_ == 0) {
      CAP_LOG("Crawl cycle: the temporal filter now averages %d frames instead of the default 4",
              verdict);
    } else {
      CAP_LOG("Crawl cycle: the temporal filter now averages %d frames instead of %d", verdict,
              crawlCycle_);
    }
    crawlCycle_ = verdict;
  }
  crawlCandidate_ = verdict;
}

bool VideoRenderer::UploadFrame(const FrameView& frame) {
  if (!frame.valid() || planeCount_ == 0) return false;
  // On the GPU already: nothing to measure on the CPU, which is no loss, since
  // a desktop has no levels, fields or crawl to find.
  const bool onGpu = frame.slot >= 0;
  if (onGpu && !sourceFrames_) return false;

  // Measured after Present (AnalyzeAfterPresent): none of them has to be done
  // for this picture, and a verdict a frame later changes nothing.
  analysisFrame_ = frame;
  analysisPending_ = !onGpu;

  // Before anything is written over: the frame currently in the planes moves
  // into the ring. One copy, whatever the depth. Skipped entirely unless
  // something that reads the history is on, so nobody pays for a filter they
  // have not switched on.
  if (historyWanted_ && hasFrame_) {
    passes_->PushHistory(historyWrite_, planeCount_);
    historyWrite_ = (historyWrite_ + 1) % kHistoryDepth;
    if (historyCount_ < kHistoryDepth) ++historyCount_;
  } else if (!historyWanted_) {
    historyWrite_ = 0;
    historyCount_ = 0;
  }

  bool ok = false;
  if (onGpu) {
    ok = passes_->CopySourceFrame(frame.slot);
    if (ok) hasFrame_ = remNewFrame_ = true;
    return ok;
  }
  switch (kind_) {
    case FormatKind::Yuy2:
    case FormatKind::Uyvy:
    case FormatKind::Yvyu: ok = UploadPacked(frame); break;
    case FormatKind::Nv12: ok = UploadNv12(frame); break;
    case FormatKind::P010: ok = UploadP010(frame); break;
    case FormatKind::Planar420: ok = UploadPlanar(frame); break;
    case FormatKind::Rgb:
    default:
      ok = source_.layout == PixelLayout::Bgr24 ? UploadRgb24(frame) : UploadRgb32(frame);
      break;
  }
  if (ok) hasFrame_ = true;
  if (ok) remNewFrame_ = true;
  // Nach dem Hochladen, weil das Bild dann im Cache liegt; siehe AnalyzeCrawl.
  if (ok) SampleCrawl(frame);
  return ok;
}

namespace {

// Copies `rows` scanlines, honouring both the source and the mapped pitch.
void CopyRows(const MappedPlane& dst, const uint8_t* src, size_t srcPitch,
              size_t bytesPerRow, int rows) {
  const size_t copy = std::min(bytesPerRow, dst.rowPitch);
  for (int y = 0; y < rows; ++y) {
    memcpy(dst.data + (size_t)y * dst.rowPitch, src + (size_t)y * srcPitch, copy);
  }
}

}  // namespace

bool VideoRenderer::UploadPacked(const FrameView& frame) {
  const int w = source_.width;
  const int h = source_.height;
  const size_t srcPitch = source_.stride > 0 ? (size_t)source_.stride : (size_t)w * 2;
  if (frame.size < srcPitch * (size_t)h) return false;

  MappedPlane mapped;
  if (!passes_->MapPlane(0, &mapped)) return false;
  CopyRows(mapped, frame.data, srcPitch, (size_t)w * 2, h);
  passes_->UnmapPlane(0);
  return true;
}

bool VideoRenderer::UploadNv12(const FrameView& frame) {
  const int w = source_.width;
  const int h = source_.height;
  const size_t srcPitch = source_.stride > 0 ? (size_t)source_.stride : (size_t)w;
  const size_t lumaBytes = srcPitch * (size_t)h;
  const int ch = (h + 1) / 2;
  if (frame.size < lumaBytes + srcPitch * (size_t)ch) return false;

  MappedPlane mapped;

  if (!passes_->MapPlane(0, &mapped)) return false;
  CopyRows(mapped, frame.data, srcPitch, (size_t)w, h);
  passes_->UnmapPlane(0);

  if (!passes_->MapPlane(1, &mapped)) return false;
  // Interleaved chroma: (w/2) texels of two bytes each.
  CopyRows(mapped, frame.data + lumaBytes, srcPitch, (size_t)((w + 1) / 2) * 2, ch);
  passes_->UnmapPlane(1);
  return true;
}

bool VideoRenderer::BeginUiLayer() {
  if (!display_->hdrOutput()) return false;
  return passes_->BeginUiLayer(display_->width(), display_->height());
}

void VideoRenderer::CompositeUiLayer() {
  if (!display_->hdrOutput()) return;
  passes_->CompositeUiLayer(paperWhiteNits_);
}

bool VideoRenderer::UploadP010(const FrameView& frame) {
  // The same shape as NV12 with every sample twice as wide, chroma included:
  // (w/2) pairs of two sixteen bit values is w*2 bytes, the same as the luma row.
  const int w = source_.width;
  const int h = source_.height;
  const size_t srcPitch = source_.stride > 0 ? (size_t)source_.stride : (size_t)w * 2;
  const size_t lumaBytes = srcPitch * (size_t)h;
  const int ch = (h + 1) / 2;
  if (frame.size < lumaBytes + srcPitch * (size_t)ch) return false;

  MappedPlane mapped;

  if (!passes_->MapPlane(0, &mapped)) return false;
  CopyRows(mapped, frame.data, srcPitch, (size_t)w * 2, h);
  passes_->UnmapPlane(0);

  if (!passes_->MapPlane(1, &mapped)) return false;
  CopyRows(mapped, frame.data + lumaBytes, srcPitch, (size_t)((w + 1) / 2) * 4, ch);
  passes_->UnmapPlane(1);
  return true;
}

bool VideoRenderer::UploadPlanar(const FrameView& frame) {
  const int w = source_.width;
  const int h = source_.height;
  const size_t yPitch = source_.stride > 0 ? (size_t)source_.stride : (size_t)w;
  const size_t cPitch = yPitch / 2;
  const int cw = (w + 1) / 2;
  const int ch = (h + 1) / 2;
  const size_t lumaBytes = yPitch * (size_t)h;
  const size_t chromaBytes = cPitch * (size_t)ch;
  if (frame.size < lumaBytes + chromaBytes * 2 || cPitch == 0) return false;

  const uint8_t* first = frame.data + lumaBytes;
  const uint8_t* second = first + chromaBytes;
  // YV12 stores V before U; I420/IYUV store U before V. Bind so that plane 1 is
  // always U and plane 2 always V.
  const uint8_t* uPlane = planarUvSwapped_ ? second : first;
  const uint8_t* vPlane = planarUvSwapped_ ? first : second;

  MappedPlane mapped;

  if (!passes_->MapPlane(0, &mapped)) return false;
  CopyRows(mapped, frame.data, yPitch, (size_t)w, h);
  passes_->UnmapPlane(0);

  if (!passes_->MapPlane(1, &mapped)) return false;
  CopyRows(mapped, uPlane, cPitch, (size_t)cw, ch);
  passes_->UnmapPlane(1);

  if (!passes_->MapPlane(2, &mapped)) return false;
  CopyRows(mapped, vPlane, cPitch, (size_t)cw, ch);
  passes_->UnmapPlane(2);
  return true;
}

bool VideoRenderer::UploadRgb24(const FrameView& frame) {
  const int w = source_.width;
  const int h = source_.height;
  const size_t srcPitch = source_.stride > 0 ? (size_t)source_.stride : (((size_t)w * 3 + 3) & ~3u);
  if (frame.size < srcPitch * (size_t)h) return false;

  MappedPlane mapped;
  if (!passes_->MapPlane(0, &mapped)) return false;

  // DirectShow delivers B G R and the texture is BGRA, so a pixel is its three
  // bytes plus alpha: one four byte read, whose fourth byte is the next pixel's
  // blue and gets covered by the alpha, and one four byte write. The row's last
  // pixel reads its three alone, so nothing past the row is touched.
  for (int y = 0; y < h; ++y) {
    const uint8_t* src = frame.data + (size_t)y * srcPitch;
    uint32_t* dst = reinterpret_cast<uint32_t*>(mapped.data + (size_t)y * mapped.rowPitch);
    int x = 0;
    for (; x < w - 1; ++x, src += 3) {
      uint32_t v;
      memcpy(&v, src, 4);
      dst[x] = v | 0xFF000000u;
    }
    dst[x] = 0xFF000000u | src[0] | (uint32_t)src[1] << 8 | (uint32_t)src[2] << 16;
  }
  passes_->UnmapPlane(0);
  return true;
}

bool VideoRenderer::UploadRgb32(const FrameView& frame) {
  const int w = source_.width;
  const int h = source_.height;
  const size_t srcPitch = source_.stride > 0 ? (size_t)source_.stride : (size_t)w * 4;
  if (frame.size < srcPitch * (size_t)h) return false;

  MappedPlane mapped;
  if (!passes_->MapPlane(0, &mapped)) return false;
  CopyRows(mapped, frame.data, srcPitch, (size_t)w * 4, h);
  passes_->UnmapPlane(0);
  return true;
}

// ------------------------------------------------------------------- drawing

// ----------------------------------------------------------------- readback

void VideoRenderer::SetReadbackWanted(const YuvFormat* record, const YuvFormat* camera) {
  const YuvFormat* want[kYuvStreams] = {record, camera};
  for (int s = 0; s < kYuvStreams; ++s) {
    if (want[s]) yuv_[s].format = *want[s];
    if (yuv_[s].wanted == (want[s] != nullptr)) continue;
    yuv_[s].wanted = want[s] != nullptr;
    if (!want[s]) ReleaseYuv((Yuv)s);
  }
}

void VideoRenderer::ReleaseYuv(Yuv stream) {
  YuvRing& ring = yuv_[(int)stream];
  if (ring.mapped >= 0 && display_) passes_->UnmapYuv((int)stream, ring.mapped);
  // A slot drawn into and not handed on yet goes back. Asking first keeps its
  // key right, should its submit have gone out.
  if (ring.shared && ring.sharedPending >= 0) {
    passes_->SharedSubmitted((int)stream);
    ring.shared->state[ring.sharedPending].store(SharedFrames::Free, std::memory_order_release);
  }
  passes_->ReleaseYuvStream((int)stream);
  const bool wanted = ring.wanted;
  const YuvFormat format = ring.format;
  ring = YuvRing();
  ring.wanted = wanted;
  ring.format = format;
}

void VideoRenderer::QueueReadback() {
  if (!passes_->hasIntermediate() || !display_) return;

  // Straight off the intermediate whenever it already is what a stream wants:
  // same size, nothing to do. Otherwise through the delivery pass, which
  // handles either reason or both at once, and only once for both streams.
  //
  // For PQ the linear light delivery: resample first, and only then lay on
  // the curve. The other way round would interpolate between PQ coded values,
  // which are not proportional to anything, and every soft edge would end up
  // at the wrong brightness.
  //
  // A recording at its own size always takes the pass, into its own target.
  int delivered[kDeliveryTargets] = {};  // per target: 0 not yet, 1 done, -1 failed
  for (int s = 0; s < kYuvStreams; ++s) {
    const YuvRing& ring = yuv_[s];
    if (!ring.wanted) continue;
    const bool half = ring.format.pq();
    if (half && !sourceHdr()) continue;
    PassImage target;
    if (s == (int)Yuv::Record && recordScaled_) {
      target = half ? PassImage::RecordHalf : PassImage::Record;
    } else if (half ? deliveryHalfNeeded() : deliveryNeeded()) {
      target = half ? PassImage::DeliveryHalf : PassImage::Delivery;
    } else {
      QueueYuv((Yuv)s, PassImage::Intermediate);
      continue;
    }
    int& done = delivered[DeliveryIndex(target)];
    if (done == 0) done = RenderDelivery(target) ? 1 : -1;
    if (done > 0) QueueYuv((Yuv)s, target);
  }
}

void VideoRenderer::QueueYuv(Yuv stream, PassImage from) {
  YuvRing& ring = yuv_[(int)stream];
  if (!ring.wanted) return;

  const bool own = RecordImage(from);
  const int width = own ? recordWidth_ : deliveryWidth_ & ~1;
  const int height = own ? recordHeight_ : deliveryHeight_ & ~1;
  const YuvFormat format = ring.format;

  // Into a free shared slot. A picture of another size has no place there;
  // the recorder was made for one.
  if (ring.shared) {
    SharedFrames& frames = *ring.shared;
    if (ring.sharedBroken || ring.sharedPending >= 0 || frames.width != width ||
        frames.height != height) {
      return;
    }
    for (int slot = 0; slot < SharedFrames::kSlots; ++slot) {
      uint8_t free = SharedFrames::Free;
      if (!frames.state[slot].compare_exchange_strong(free, SharedFrames::Writing,
                                                      std::memory_order_acquire)) {
        continue;
      }
      if (passes_->ConvertToShared((int)stream, slot, from, YuvParamsFor(format, width, height))) {
        ring.sharedPending = slot;
      } else {
        frames.state[slot].store(SharedFrames::Free, std::memory_order_release);
        if (++ring.sharedFailures >= 3) {
          ring.sharedBroken = true;
          CAP_WARN("Shared recording frames could not be written; reading back instead");
        }
      }
      return;
    }
    return;  // all three busy: the recorder is behind, and this frame is dropped
  }

  // Resolution changed (crop, or the card switched mode): start over. Both
  // sizes even, which the chroma rows want.
  // The format changing does the same.
  if (ring.width != width || ring.height != height || ring.made != format) {
    ReleaseYuv(stream);
    ring.width = width;
    ring.height = height;
    ring.made = format;
    ring.failed = !passes_->CreateYuvStream((int)stream, YuvColumns(format.layout, width),
                                            YuvRows(format.layout, height),
                                            format.sampleBytes() == 2);
  }

  // The slot about to be written must not be the one the caller still holds.
  if (ring.failed || ring.write == ring.mapped) return;

  passes_->ConvertToYuv((int)stream, ring.write, from, YuvParamsFor(format, width, height));
  ring.write = (ring.write + 1) % kReadbackSlots;
  if (ring.queued < kReadbackSlots) ++ring.queued;
}

YuvParams VideoRenderer::YuvParamsFor(const YuvFormat& format, int width, int height) const {
  YuvParams params = {};
  switch (format.matrix) {
    case YuvMatrix::Bt709:
      params.kr = 0.2126f;
      params.kb = 0.0722f;
      break;
    case YuvMatrix::Bt601:
      params.kr = 0.299f;
      params.kb = 0.114f;
      break;
    case YuvMatrix::Bt2020Pq:
      params.kr = 0.2627f;
      params.kb = 0.0593f;
      params.paperWhite = paperWhiteNits_;
      params.pq = 1;
      params.shift = format.msb ? 6 : 0;
      break;
  }
  params.layout = (uint32_t)format.layout;
  params.width = width;
  params.height = height;
  return params;
}

bool VideoRenderer::AttachShared(Yuv stream, const std::shared_ptr<SharedFrames>& frames) {
  YuvRing& ring = yuv_[(int)stream];
  if (ring.shared == frames) return !ring.sharedBroken;
  ReleaseYuv(stream);
  if (!frames) return true;
  if (!passes_->AttachSharedYuv((int)stream, frames)) {
    CAP_WARN("Shared recording frames cannot be used here; reading back instead");
    return false;
  }
  ring.shared = frames;
  return true;
}

int VideoRenderer::TakeSharedFrame(Yuv stream) {
  YuvRing& ring = yuv_[(int)stream];
  if (!ring.shared || ring.sharedPending < 0) return -1;
  const int done = passes_->SharedSubmitted((int)stream);
  if (done == 0) return -1;
  const int slot = ring.sharedPending;
  ring.sharedPending = -1;
  if (done < 0) {
    ring.shared->state[slot].store(SharedFrames::Free, std::memory_order_release);
    if (++ring.sharedFailures >= 3 && !ring.sharedBroken) {
      ring.sharedBroken = true;
      CAP_WARN("Shared recording frames could not be handed over; reading back instead");
    }
    return -1;
  }
  ring.sharedFailures = 0;
  return slot;
}

bool VideoRenderer::FetchReadback(Yuv stream, ReadbackFrame* out) {
  YuvRing& ring = yuv_[(int)stream];
  if (!ring.wanted || ring.failed || !display_ || ring.queued < kReadbackSlots) return false;
  if (ring.mapped >= 0) return false;  // previous frame not released yet

  // Oldest slot: two copies have been queued behind it, so the GPU is long done
  // and the map returns immediately instead of stalling the pipeline.
  const int slot = ring.write;
  MappedImage mapped;
  if (!passes_->MapYuv((int)stream, slot, &mapped)) return false;

  ring.mapped = slot;
  out->data = mapped.data;
  out->stride = (int)mapped.rowPitch;
  out->width = ring.width;
  out->height = ring.height;
  out->format = ring.made;
  out->size = mapped.rowPitch * (size_t)YuvRows(ring.made.layout, ring.height);
  return true;
}

void VideoRenderer::ReleaseReadback(Yuv stream) {
  YuvRing& ring = yuv_[(int)stream];
  if (ring.mapped < 0 || !display_) return;
  passes_->UnmapYuv((int)stream, ring.mapped);
  ring.mapped = -1;
}

std::unique_ptr<StillCopy> VideoRenderer::CopyStill() {
  if (!passes_->hasIntermediate() || !display_ || passes_->intermediateWidth() <= 0 ||
      passes_->intermediateHeight() <= 0) {
    return nullptr;
  }

  // Same two reasons as the recording path: square pixels, and eight bits out
  // of a picture that may not be eight bits. Either one sends the still through
  // the delivery pass first. The HDR case is not new here so much as newly
  // correct -- copying a half float intermediate straight into an eight bit
  // staging texture never was a legal copy.
  const bool viaDelivery = deliveryNeeded();
  if (viaDelivery && !RenderDelivery(PassImage::Delivery)) return nullptr;
  const PassImage from = viaDelivery ? PassImage::Delivery : PassImage::Intermediate;
  const int fromW = viaDelivery ? deliveryWidth_ : passes_->intermediateWidth();
  const int fromH = viaDelivery ? deliveryHeight_ : passes_->intermediateHeight();
  return passes_->CopyStill(from, fromW, fromH);
}

// Shape the picture wants to be seen in, width over height.
//
// Built from the *cropped* size rather than the output size, and that is the
// whole subtlety of it. Line doubling puts two rows where the signal has one
// and a quarter turn moves the lines onto the other axis; neither changes what
// shape the picture is, so neither may be allowed to leak in through a pixel
// count. Only cropping and the turn itself really move the answer.
double VideoRenderer::TargetAspect(const ImageSettings& image) const {
  const int w = croppedWidth_;
  const int h = croppedHeight_;
  if (w <= 0 || h <= 0) return 0.0;

  const bool turned =
      image.rotation == Rotation::Cw90 || image.rotation == Rotation::Ccw90;

  // A forced aspect describes the signal, not the window: turn a 4:3 console on
  // its side and what you should be looking at is 3:4.
  if (image.aspect == AspectMode::Force16x9) return turned ? 9.0 / 16.0 : 16.0 / 9.0;
  if (image.aspect == AspectMode::Force4x3) return turned ? 3.0 / 4.0 : 4.0 / 3.0;

  // Quadratische Pixel: die Form kommt nicht aus der Norm, sondern aus dem
  // Raster, das die Konsole gezeichnet hat -- so breit wie hoch, jeder Punkt
  // einzeln. Fuer 4:3 muesste ein SNES-Pixel 8:7 sein, und wer das nicht will,
  // will das hier.
  //
  // Die Zeilen weiss das Programm, die Spalten nicht: ueber die Leitung kam ein
  // Spannungsverlauf, und wie oft die Konsole ihn umgeschaltet hat, steht
  // nirgends darin -- deshalb kommt die Zahl aus "Breite der Quelle". Hier
  // zaehlt aber der Ausschnitt, also muss sie im selben Verhaeltnis mitgehen.
  //
  // Und die Konsole zeichnet nicht ueber die ganze Zeile, die die Karte
  // abtastet: ihre 256 oder 320 Pixel brauchen etwa 47,7 der 53,3 us, egal mit
  // welchem Pixeltakt. Ein SNES legt 256 seiner 341 Punkte pro Zeile auf 858
  // (525 Zeilen) oder 864 Proben (625 Zeilen), also 644 oder 649 der 720 --
  // gemessen 2,534 Proben pro Pixel, siehe AnalyzePixelGrid. Die Breite der
  // Quelle als Breite des Konsolenbilds zu nehmen machte jedes Pixel ein
  // Zehntel zu schmal.
  //
  // Steht dort keine Angabe, bleiben nur die Proben der Karte. Sie als
  // quadratisch zu nehmen ist keine Notloesung, sondern genau die Frage, die
  // der Modus stellt -- und 668 Proben auf 448 Zeilen sind 1,49.
  if (image.aspect == AspectMode::SquarePixels) {
    // Halbhoch verpackt heisst: die Karte hat jede Zeile doppelt abgelegt, die
    // Quelle hat halb so viele. Die Zeilenverdopplung dagegen steckt in
    // outputHeight_, nicht in croppedHeight_, und geht hier nichts an.
    const double lines = coSitedFields_ ? (double)h * 0.5 : (double)h;
    double cols = (double)w;
    if (image.nativeWidth > 0 && source_.width > 0) {
      double span = (double)source_.width;
      if (analogueSource_ && source_.height <= kStandardLines) {
        const bool lines625 = source_.height == 288 || source_.height >= 540;
        span *= (lines625 ? 864.0 : 858.0) * 256.0 / (341.0 * 720.0);
      }
      cols = (double)image.nativeWidth * (double)w / span;
    }
    if (lines > 0.0 && cols > 0.0) {
      const double dar = cols / lines;
      return turned ? 1.0 / dar : dar;
    }
  }

  double dar = (double)w / (double)h;
  if (source_.aspectX > 0 && source_.aspectY > 0 && source_.width > 0 &&
      source_.height > 0) {
    // The media type's aspect describes the whole uncropped frame, so it has to
    // be reduced to a per-pixel figure first -- how much wider a source pixel
    // is than it is tall. Otherwise a cropped picture comes out stretched.
    const double par = ((double)source_.aspectX / (double)source_.aspectY) *
                       ((double)source_.height / (double)source_.width);
    if (par > 0.0) dar = (double)w * par / (double)h;
  } else if (analogueSource_ && source_.width > 0 && source_.height > 0) {
    // Kein Seitenverhaeltnis im Medientyp -- aber am Analogeingang muss auch
    // keines drinstehen, weil es dort nur eines gibt.
    //
    // Eine analoge Bildzeile ist keine Reihe von Bildpunkten, sondern ein
    // durchgehender Spannungsverlauf; die 720 Werte sind die Abtastung, die
    // sich die Karte ausgesucht hat, und ueber die Form des Bildes sagen sie
    // nichts. Die steht in der Norm, und die kennt genau eine: 4:3. Wer das
    // ignoriert, zeigt PAL mit 720/576 = 1,25 an und nimmt es auch so auf --
    // sechs Prozent zu schmal, ein Kreis wird zum stehenden Ei.
    //
    // Die SA7160 tut genau das: sie beschreibt Composite mit
    // `FORMAT_VideoInfo`, und die Struktur hat gar kein Feld dafuer. Am
    // 30.08. um 13:55 Uhr kam der Screenshot deshalb als 720x576 heraus statt
    // als 768x576, und im Log stand keine einzige Zeile ueber quadratische
    // Pixel -- der Durchgang lief, verglich 1,25 mit 1,25 und hatte nichts zu
    // tun.
    //
    // Anamorphes PAL waere die Ausnahme, aber die steht im WSS-Signal der
    // Austastluecke, und das reicht keine Karte hier durch. Dafuer gibt es die
    // feste 16:9-Einstellung.
    const double par = (4.0 / 3.0) * ((double)source_.height / (double)source_.width);
    if (par > 0.0) dar = (double)w * par / (double)h;
  }
  if (dar <= 0.0) dar = (double)w / (double)h;
  return turned ? 1.0 / dar : dar;
}

// What size the picture leaves at, for everything that is not the window.
//
// The window can show non-square pixels for nothing: it simply draws into a
// rectangle of the right shape. A file cannot -- it is a grid, and a grid has
// no room for "these pixels are not square" -- so anything leaving gets
// resampled instead, and PAL's 720x576 goes out as 768x576.
//
// On HDMI the pixels are already square, the two sizes come out equal, and the
// whole pass is skipped.
void VideoRenderer::ComputeDeliverySize(const ImageSettings& image) {
  deliveryWidth_ = outputWidth_;
  deliveryHeight_ = outputHeight_;
  deliveryFilter_ = (int)image.filter;
  deliverySharpen_ = Clamp(image.sharpen, 0.0f, 1.0f);

  deliveryBrightness_ = Clamp(image.brightness, -1.0f, 1.0f);
  deliveryContrast_ = Clamp(image.contrast, 0.0f, 2.0f);
  deliverySaturation_ = Clamp(image.saturation, 0.0f, 2.0f);
  deliveryHue_ = Clamp(image.hue, -180.0f, 180.0f) * 3.14159265358979f / 180.0f;
  deliveryProcAmp_ = image.procAmpToOutput;
  compareSplit_ = image.compare ? Clamp(image.compareSplit, 0.0f, 1.0f) : -1.0f;
  compareAxis_ = image.compareHorizontal ? 1 : 0;
  rotation_ = (int)image.rotation;

  if (!image.squarePixelOutput) return;
  if (outputWidth_ <= 0 || outputHeight_ <= 0) return;
  // Stretch has no shape to resample to: it takes whatever the window happens
  // to be, which is not a property of the picture at all.
  //
  // Integer used to be exempt as well, on the grounds that it was a promise
  // about pixels. It is not -- the whole-number factor is a property of the
  // *display*, worked out from the window size, and a file has no window. What
  // Integer does have since 3.6.3 is a shape, the same one every other mode
  // has, and leaving it out here would put the wrong shape in every recording.
  if (image.aspect == AspectMode::Stretch) return;

  const double target = TargetAspect(image);
  if (target <= 0.0) return;

  // Not an exact comparison. A card is free to describe 16:9 as 157:88 or to
  // round its own numbers, and a fifth of a percent of aspect is a pixel or two
  // -- nowhere near worth resampling a whole frame for, and the resample would
  // do more damage than the error it corrects.
  const double have = (double)outputWidth_ / (double)outputHeight_;
  if (std::abs(have - target) <= target * 0.005) return;

  // Grow the short axis rather than shrink the long one. Resampling can only
  // lose detail, so a pass that has to happen anyway should at least not throw
  // samples away on top of it.
  int w = outputWidth_;
  int h = outputHeight_;
  if (target > have) {
    w = (int)std::lround((double)outputHeight_ * target);
  } else {
    h = (int)std::lround((double)outputWidth_ / target);
  }
  // Every encoder in reach subsamples chroma, and half of an odd number is not
  // a number of pixels. x264 refuses outright; others round quietly and shear.
  // To the *nearest* even, not upwards: rounding 721 up to 722 would invent a
  // resampling pass out of a rounding error.
  w = 2 * (int)std::lround((double)w / 2.0);
  h = 2 * (int)std::lround((double)h / 2.0);
  w = std::max(2, std::min(w, 8192));
  h = std::max(2, std::min(h, 8192));

  // After that rounding there may be no difference left at all.
  if (w == outputWidth_ && h == outputHeight_) return;

  deliveryWidth_ = w;
  deliveryHeight_ = h;

  // Worth a line in the log: it changes the size of every recording, every
  // screenshot and the camera, and it is the first thing to look at when one of
  // them comes out an unexpected shape.
  if (w != loggedDeliveryW_ || h != loggedDeliveryH_ || outputWidth_ != loggedOutW_ ||
      outputHeight_ != loggedOutH_) {
    loggedDeliveryW_ = w;
    loggedDeliveryH_ = h;
    loggedOutW_ = outputWidth_;
    loggedOutH_ = outputHeight_;
    CAP_LOG("Output to square pixels: %dx%d -> %dx%d (aspect ratio %.4f)",
            outputWidth_, outputHeight_, w, h, target);
  }
}

void VideoRenderer::ComputeRecordSize() {
  const int width = outputWidth();
  const int height = outputHeight();
  CappedRecordSize(width, height, recordLines_, &recordWidth_, &recordHeight_);
  recordScaled_ = recordWidth_ != (width & ~1) || recordHeight_ != (height & ~1);
}

bool VideoRenderer::PictureSizeAt(int factor, int* w, int* h) const {
  if (!hasFrame_ || factor < 1 || pictureAspect_ <= 0.0 || outputWidth_ <= 0 ||
      outputHeight_ <= 0)
    return false;
  // Same arithmetic as the Integer branch of ComputeDestRectIn: the factor goes
  // on the lines, the other side follows the aspect. Rounded up rather than to
  // nearest, so the Integer fit, which floors, still finds `factor` in it.
  if (pictureTurned_) {
    *w = outputWidth_ * factor;
    *h = (int)std::ceil((double)*w / pictureAspect_ - 1e-6);
  } else {
    *h = outputHeight_ * factor;
    *w = (int)std::ceil((double)*h * pictureAspect_ - 1e-6);
  }
  return true;
}

void VideoRenderer::ComputeDestRect(const ImageSettings& image) {
  // Fit into the window minus the reserved strip, then push the result down by
  // it. Every branch below can then go on thinking it owns the whole window.
  ComputeDestRectIn(image, display_->width(), display_->height() - topInset_);
  videoRect_.top += topInset_;
  videoRect_.bottom += topInset_;
}

void VideoRenderer::ComputeDestRectIn(const ImageSettings& image, int winW, int winH) {
  const int srcW = outputWidth_;
  const int srcH = outputHeight_;

  if (srcW <= 0 || srcH <= 0) {
    pictureAspect_ = 0.0;
    videoRect_ = Rect{0, 0, 0, 0};
    return;
  }

  double target = TargetAspect(image);
  if (target <= 0.0) target = (double)srcW / (double)srcH;
  const bool turned =
      image.rotation == Rotation::Cw90 || image.rotation == Rotation::Ccw90;
  // Kept even for Stretch: the window sizing wants the shape the picture
  // should have, not the one the window currently forces on it.
  pictureAspect_ = target;
  pictureTurned_ = turned;

  if (winW <= 0 || winH <= 0) {
    videoRect_ = Rect{0, 0, 0, 0};
    return;
  }

  if (image.aspect == AspectMode::Stretch) {
    videoRect_ = Rect{0, 0, winW, winH};
    return;
  }

  if (image.aspect == AspectMode::Integer) {
    // The whole-number factor goes on the *lines*, and the width follows the
    // aspect rather than a second factor of its own.
    //
    // Until 3.6.3 both axes took the same integer factor off the pixel counts,
    // which quietly threw the shape away: an analogue line is not a row of
    // pixels, it is a voltage the card sampled 720 times, so a picture cropped
    // to 668x448 came out at 1,49 where every other mode showed it at 1,33 --
    // twelve per cent too wide, and visible the moment you switched modes.
    //
    // The lines are the one axis where the source really has a discrete count,
    // so they are the one worth keeping whole; along a line there is nothing to
    // keep. Line doubling is already in outputHeight_ and multiplying doubled
    // rows by a whole number keeps them equal, so it needs no special case. A
    // quarter turn does: it puts the lines on the other axis.
    const int lines = turned ? srcW : srcH;
    // Largest factor that still leaves both directions inside the window.
    const double byLines =
        turned ? (double)winW / (double)lines : (double)winH / (double)lines;
    const double byOther = turned ? (double)winH * target / (double)lines
                                  : (double)winW / ((double)lines * target);
    const int scale = (int)std::floor(std::min(byLines, byOther));
    if (scale >= 1) {
      int w, h;
      if (turned) {
        w = lines * scale;
        h = (int)std::lround((double)w / target);
      } else {
        h = lines * scale;
        w = (int)std::lround((double)h * target);
      }
      w = std::max(1, std::min(w, winW));
      h = std::max(1, std::min(h, winH));
      const int ix = (winW - w) / 2;
      const int iy = (winH - h) / 2;
      videoRect_ = Rect{ix, iy, ix + w, iy + h};
      return;
    }
    // Window too small for even one line per pixel -- fall through to the
    // ordinary fit below, otherwise nothing would be visible at all.
  }

  int w = winW;
  int h = (int)std::lround(winW / target);
  if (h > winH) {
    h = winH;
    w = (int)std::lround(winH * target);
  }
  w = std::max(1, std::min(w, winW));
  h = std::max(1, std::min(h, winH));
  const int x = (winW - w) / 2;
  const int y = (winH - h) / 2;
  videoRect_ = Rect{x, y, x + w, y + h};
}

void VideoRenderer::Draw(const ImageSettings& image, int fieldIndex, bool toScreen) {
  if (!hasFrame_ || planeCount_ == 0 || !display_) return;

  const int srcW = source_.width;
  const int srcH = source_.height;

  // Cropping, clamped so at least one pixel survives even with silly values.
  const int cropL = Clamp(image.cropLeft, 0, std::max(0, srcW - 1));
  const int cropT = Clamp(image.cropTop, 0, std::max(0, srcH - 1));
  const int cropR = Clamp(image.cropRight, 0, std::max(0, srcW - 1 - cropL));
  const int cropB = Clamp(image.cropBottom, 0, std::max(0, srcH - 1 - cropT));
  croppedWidth_ = std::max(1, srcW - cropL - cropR);
  croppedHeight_ = std::max(1, srcH - cropT - cropB);

  // What comes out of the first pass. Doubling makes it taller, a quarter turn
  // swaps the axes, and everything downstream -- aspect, recording, stills --
  // reads these rather than the cropped size.
  const int doubledHeight = croppedHeight_ * (image.lineDouble ? 2 : 1);
  const bool quarterTurn =
      image.rotation == Rotation::Cw90 || image.rotation == Rotation::Ccw90;
  outputWidth_ = quarterTurn ? doubledHeight : croppedWidth_;
  outputHeight_ = quarterTurn ? croppedWidth_ : doubledHeight;

  // The size everything that is not the window leaves at, plus the filter that
  // gets it there. Worked out here because this is the only place holding the
  // settings; the readback and the stills run outside Draw and read what this
  // leaves behind.
  ComputeDeliverySize(image);
  ComputeRecordSize();

  if (!passes_->EnsureClean(srcW, srcH)) return;
  if (!EnsureIntermediate(outputWidth_, outputHeight_)) return;

  // The media type is believed when it claims interlaced; when it says nothing,
  // which is the normal case on an analogue input, the measurement decides.
  const bool interlaced =
      source_.interlaced || interlaceVerdict_ == InterlaceVerdict::Interlaced;
  Deinterlace deint = image.deinterlace;
  if (image.deinterlaceAuto && !interlaced) deint = Deinterlace::Off;
  // YADIF is not the only thing that needs yesterday's picture any more. The
  // motion compensator reads the same three frames, and reads them even when
  // the averaging above is switched off -- it works on what that one lets go.
  historyWanted_ = DeinterlaceNeedsHistory(deint) || image.temporalDenoise > 0.0f ||
                   image.motionCompensate;
  // Der Kriechzyklus wird nur gebraucht, solange der zeitliche Filter oder der
  // Entkriecher an ist; der laeuft nur bei einem gemessenen Zyklus.
  crawlWanted_ = image.temporalDenoise > 0.0f || image.extendedHistory;

  const bool isYuv = kind_ != FormatKind::Rgb;
  const bool hd = croppedHeight_ >= 720;

  ColorRange range = image.range;
  if (range == ColorRange::Auto) {
    const ColorInfo::Range said = source_.color.range;
    if (source_.color.present &&
        (said == ColorInfo::Range::Full || said == ColorInfo::Range::Limited)) {
      // The driver said so outright, which beats both measuring and guessing.
      range = said == ColorInfo::Range::Full ? ColorRange::Full : ColorRange::Limited;
    } else if (rangeVerdict_ != RangeVerdict::Pending) {
      // Measured from the picture itself. This is the case that matters on cards
      // that attach no colour description, and unlike the rule below it gives
      // the same answer whichever pixel format the card was asked for -- which
      // is correct, because the levels come from the source, not the format.
      range = rangeVerdict_ == RangeVerdict::Full ? ColorRange::Full : ColorRange::Limited;
    } else {
      // Still measuring. YUV off a capture card is limited range far more often
      // than not; RGB is usually full.
      range = isYuv ? ColorRange::Limited : ColorRange::Full;
    }
  }

  ConvertParams cb = {};
  cb.formatKind = (int32_t)kind_;
  cb.deinterlaceMode = (int32_t)deint;
  cb.fieldIndex = fieldIndex ? 1 : 0;
  cb.bottomUp = source_.bottomUp ? 1 : 0;
  cb.cropLeft = cropL;
  cb.cropTop = cropT;
  cb.srcWidth = srcW;
  cb.srcHeight = srcH;
  cb.outWidth = croppedWidth_;
  cb.outHeight = croppedHeight_;
  cb.isYuv = isYuv ? 1 : 0;
  cb.havePrev = historyCount_ > 0 ? 1 : 0;
  cb.histCount = historyCount_;
  cb.rotation = (int32_t)image.rotation;
  cb.lineDouble = image.lineDouble ? 1 : 0;
  cb.chromaSoft = Clamp(image.chromaSoft, 0, 8);
  cb.temporal = image.temporalDenoise < 0.0f   ? 0.0f
                : image.temporalDenoise > 1.0f ? 1.0f
                                               : image.temporalDenoise;
  // Kriechen zuerst, oder Ghosting zuerst -- derselbe Ausdruck an zwei
  // Arbeitspunkten.
  //
  // Das Spiel bleibt in beiden Faellen bei fuenf von 255 Stufen, und zwar
  // absichtlich: das ist nicht die Empfindlichkeit, sondern der Rauschboden der
  // Karte. Wer den wegnimmt, laesst den Filter auf ruhendem Bild an- und
  // abschalten und hat nichts gewonnen. Verschoben wird nur die Flanke: ganz
  // zu nach 26 Stufen oder schon nach 9. Dazwischen liegen genau die langsamen,
  // kontrastarmen Bewegungen, an denen die Fahne sichtbar wird.
  cb.motionSlack = 0.02f;
  cb.motionSlope = image.avoidGhosting ? 64.0f : 12.0f;
  cb.dotNotch = image.dotNotch < 0.0f   ? 0.0f
                : image.dotNotch > 1.0f ? 1.0f
                                        : image.dotNotch;
  // The subcarrier's period in samples scales with how many samples the card
  // puts on a line: the same cycle spread over more pixels is more pixels long.
  cb.carrierPeriod = (float)(carrierSamples_ * (double)srcW / 720.0);
  // All three of these are built out of that period rather than out of a table
  // of standards, which is what makes them work on NTSC, PAL, PAL M, PAL N and
  // SECAM without knowing which one is in front of them.
  cb.motionComp = image.motionCompensate ? 1 : 0;
  // Auf einem aus zwei Halbbildern verwobenen Bild liegt die naechste Zeile
  // desselben Halbbilds zwei Zeilen weiter; die dazwischen ist aus dem anderen
  // und zeitlich versetzt. Solange die Messung noch laeuft, gilt eins.
  cb.motionRows = interlaced ? 2 : 1;
  cb.chromaLinear = analogueSource_ ? 0 : 1;
  cb.chromaRestore = analogueSource_ ? 1 : 0;
  // The crawl remover, for analogue sources whose crawl was measured to repeat
  // every 2 or 4 frames. Its fits know those two rhythms; on any other (a
  // 3-frame cycle, SECAM, a drifting carrier) it stays off and the averaging
  // works on the captured frames as before.
  cb.remover =
      image.extendedHistory && analogueSource_ && (crawlCycle_ == 2 || crawlCycle_ == 4) ? 1 : 0;
  cb.remNew = remNewFrame_ ? 1 : 0;
  remNewFrame_ = false;
  cb.remP0[0] = 3.0f;   // sig2
  cb.remP0[1] = 0.1f;   // tau
  // The spatial fallback only under a 4.43 MHz carrier. At 3.58 MHz its nine
  // taps take picture detail for carrier and leave a standing pattern of their
  // own (PAL-M 0.55 against 0.16 from the decoder); without it the fits reach
  // the decoder there. At 4.43 MHz it keeps fast motion closer to the picture
  // (2.5 against 3.1).
  cb.remP0[2] = carrierSamples_ < 3.4 ? 3.0f : 1e4f;   // ksp
  cb.remP0[3] = 0.2f;   // marg
  cb.remP1[0] = 1.0f;   // kfac
  cb.remP1[1] = 1.0f;   // black
  cb.remP1[2] = 0.02f;  // gmin
  cb.remP1[3] = 4.0f;   // glo
  cb.bandwidth = image.bandwidthRestore < 0.0f   ? 0.0f
                 : image.bandwidthRestore > 1.0f ? 1.0f
                                                 : image.bandwidthRestore;
  cb.adaptChroma = image.adaptiveChroma ? 1 : 0;
  cb.compareSplit = image.compare ? Clamp(image.compareSplit, 0.0f, 1.0f) : -1.0f;
  cb.compareAxis = image.compareHorizontal ? 1 : 0;
  cb.coSitedPhase = coSitedFields_ ? coSitedPhase_ : -1;
  // Ueber wie viele Bilder der zeitliche Filter mittelt: den an dieser Quelle
  // gemessenen Zyklus, sonst vier. Eine digitale Quelle hat keinen Traeger, und
  // ein Zyklus, der von einer analogen davor stehen geblieben ist, gilt fuer sie
  // nicht.
  cb.crawlCycle = analogueSource_ && crawlCycle_ >= 2 && crawlCycle_ <= 4 ? crawlCycle_ : 4;
  if (range == ColorRange::Limited) {
    cb.yOffset = 16.0f / 255.0f;
    cb.yScale = 255.0f / 219.0f;
    cb.cScale = 255.0f / 224.0f;
  } else {
    cb.yOffset = 0.0f;
    cb.yScale = 1.0f;
    cb.cScale = 1.0f;
  }
  // scRGB has eighty nits at 1.0; the passes want the desktop's white there.
  if (source_.layout == PixelLayout::Rgba16F) {
    cb.yOffset = 0.0f;
    cb.yScale = 80.0f / std::max(source_.whiteNits, 1.0f);
  }
  ColorMatrix matrix = image.matrix;
  if (matrix == ColorMatrix::Auto) {
    const ColorInfo::Matrix said = source_.color.matrix;
    if (source_.color.present &&
        (said == ColorInfo::Matrix::BT709 || said == ColorInfo::Matrix::BT601)) {
      matrix = said == ColorInfo::Matrix::BT709 ? ColorMatrix::BT709 : ColorMatrix::BT601;
    } else if (source_.formatMatrix == ColorInfo::Matrix::BT709) {
      // A format that carries BT.709 by definition, the way HDYC does.
      matrix = ColorMatrix::BT709;
    }
  }
  MatrixCoefficients(matrix, hd, cb.coef);
  cardFullRange_ = range == ColorRange::Full;
  cardBt709_ = matrix == ColorMatrix::BT709 || (matrix == ColorMatrix::Auto && hd);

  cb.pixelScale = (kind_ == FormatKind::P010 && tenBitContainer_) ? 65535.0f / 65472.0f : 1.0f;
  cb.transfer = (int32_t)hdrTransfer_;
  cb.gamut = hdrWideGamut_ ? 1 : 0;

  passes_->CleanAndConvert(cb, srcW, srcH, outputWidth_, outputHeight_, historyWrite_);

  // ---- pass 3: scale onto the back buffer ----

  // Queue the recording copy here, between the passes: the intermediate holds
  // the finished picture at source resolution, and the copy runs on the GPU
  // while pass 2 is being set up rather than blocking anything.
  QueueReadback();
  if (!toScreen) return;

  ComputeDestRect(image);
  const int dstW = videoRect_.width();
  const int dstH = videoRect_.height();
  if (dstW <= 0 || dstH <= 0) return;

  ScaleParams sc = {};
  sc.srcSize[0] = (float)outputWidth_;
  sc.srcSize[1] = (float)outputHeight_;
  sc.dstSize[0] = (float)dstW;
  sc.dstSize[1] = (float)dstH;
  sc.filter = (int32_t)image.filter;
  if (image.filter == ScaleFilter::FsrEasu || image.filter == ScaleFilter::FsrEasuRcas) {
    PopulateFsrEasuConstants(sc.srcSize[0], sc.srcSize[1], sc.dstSize[0], sc.dstSize[1],
                             sc.easuCon);
  }
  sc.sharpen = Clamp(image.sharpen, 0.0f, 1.0f);
  sc.scanlines = Clamp(image.scanlines, 0.0f, 1.0f);
  sc.mask = (int32_t)Clamp(image.mask, 0, 2);
  sc.maskStrength = Clamp(image.maskStrength, 0.0f, 1.0f);
  // Only meaningful when it is actually below what the card delivers; asking to
  // "recover" a grid wider than the samples there are would invent detail.
  // Without snapping the number only shapes the picture (TargetAspect). Where
  // the grid sits is measured (AnalyzePixelGrid); until then nothing snaps.
  const int wanted = image.nativeSnap && image.nativeWidth > 0 && image.nativeWidth < srcW
                         ? Clamp(image.nativeWidth, 64, 4096)
                         : 0;
  // No width at all on an analogue standard definition source: look for one.
  // Never on HDMI, where a console's pixels arrive scaled by the console.
  const bool detect = image.nativeWidth <= 0 && analogueSource_ && srcH <= kStandardLines;
  if (wanted != gridWanted_ || detect != gridDetect_) {
    gridWanted_ = wanted;
    gridDetect_ = detect;
    gridLooks_ = 0;
    gridEnergy_.clear();
    gridPeriod_ = 0.0;
    gridSearchWide_ = true;
    gridDetectRun_ = 0;
    gridDetectPeriod_ = 0.0;
    gridSuggest_ = 0;
  }
  sc.nativeSpan = 0.0f;
  sc.nativeOffset = 0.0f;
  if (wanted > 0 && gridPeriod_ > 0.0 && !quarterTurn) {
    // Into the cropped, possibly half-turned intermediate.
    double off = gridOffset_ - cropL;
    if (image.rotation == Rotation::Half) off = (double)croppedWidth_ - off;
    off = std::fmod(off, gridPeriod_);
    if (off < 0.0) off += gridPeriod_;
    sc.nativeSpan = (float)gridPeriod_;
    sc.nativeOffset = (float)off;
    // Rebuilt rather than averaged where the blur is known, which takes an
    // analogue source. Worked out again only when the grid moves by more than
    // its own measuring noise, the blur has been measured, or the
    // demodulator's window changes.
    if (analogueSource_) {
      const double key[4] = {gridPeriod_, gridBlur_ > 0.0 ? gridBlur_ : kCardBlur * srcW / 720.0,
                             cb.carrierPeriod, cb.dotNotch > 0.0f ? cb.dotNotch : 0.0};
      if (std::abs(key[0] - gridKernelFor_[0]) > 0.01 || key[1] != gridKernelFor_[1] ||
          key[2] != gridKernelFor_[2] || key[3] != gridKernelFor_[3]) {
        GridKernel(key[0], key[1], key[2], key[3], gridKernel_);
        std::copy(key, key + 4, gridKernelFor_);
        CAP_LOG("Pixel grid: rebuild weights %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f",
                gridKernel_[0], gridKernel_[1], gridKernel_[2], gridKernel_[3], gridKernel_[4],
                gridKernel_[5], gridKernel_[6], gridKernel_[7]);
      }
      std::copy(gridKernel_, gridKernel_ + 8, sc.nativeKernel);
    }
  }
  // Sharpening stands down on a snapped picture. Its neighbours are the
  // samples a texel away, not the console's pixels, so on a block seven screen
  // pixels wide it draws the sub-pixel edges back in that the snap took out --
  // an outline comes out doubled. On an analogue source the rebuild above is
  // what sharpening means on a grid.
  if (sc.nativeSpan > 0.0f) sc.sharpen = 0.0f;

  // How many rows of the intermediate make up one line the console drew.
  // Doubling and co-sited fields each put two rows where the signal has one;
  // a quarter turn puts the lines along the other axis entirely, and rather
  // than draw them sideways the effect simply stands down.
  float pitch = 1.0f;
  // Zuerst die Verdopplung, denn sie steckt schon in outputHeight_ und ist
  // unabhaengig davon, wie viele Zeilen die Karte hergegeben hat.
  if (image.lineDouble) pitch *= 2.0f;
  // Eine angesagte Zeilenzahl sticht die Messung. Sie beantwortet dieselbe
  // Frage -- wie viele gelieferte Zeilen auf eine echte kommen -- nur eben mit
  // Wissen statt mit einem Verdacht, und sie kann Faktoren wie 1080/480 = 2,25
  // ausdruecken, die keine Messung je vorschlagen wuerde.
  if (image.sourceLines > 0 && source_.height > 0 &&
      image.sourceLines <= source_.height) {
    pitch *= (float)source_.height / (float)image.sourceLines;
  } else if (coSitedFields_) {
    pitch *= 2.0f;
  }
  const bool turned =
      image.rotation == Rotation::Cw90 || image.rotation == Rotation::Ccw90;
  sc.linePitch = turned ? 0.0f : pitch;

  // Dieselbe Rechnung, die der Shader gleich anstellt, hier einmal aufgehoben:
  // wie viele Ausgabezeilen auf eine Bildzeile kommen. Unter zwei kann er keine
  // Luecke zeichnen, und dann soll der Regler dazu sagen koennen, warum er
  // nichts tut -- eine Zahl im Fenster ist eine Erklaerung, ein wirkungsloser
  // Schieber ist ein Raetsel.
  if (turned || pitch <= 0.0f || outputHeight_ <= 0) {
    scanlineRoom_ = 0.0f;
  } else {
    const float lines = (float)outputHeight_ / pitch;
    scanlineRoom_ = lines > 0.0f ? (float)dstH / lines : 0.0f;
  }
  sc.transfer = (int32_t)hdrTransfer_;
  sc.outputHdr = hdrOutput_ ? 1 : 0;
  sc.paperWhite = paperWhiteNits_;
  sc.sourcePeak = sourcePeakNits_;
  sc.displayPeak = displayPeakNits_;

  // The window always gets them -- that is what the sliders are for. Whether
  // they also go into a file is decided in RenderDelivery, not here.
  sc.procAmp = procAmpActive() ? 1 : 0;
  sc.brightness = deliveryBrightness_;
  sc.contrast = deliveryContrast_;
  sc.saturation = deliverySaturation_;
  sc.hue = deliveryHue_;
  sc.compareSplit = compareSplit_;
  sc.compareAxis = compareAxis_;
  sc.rotation = rotation_;

  // The console pixels once per frame, cleaned up across neighbours of the
  // same colour, for both the window and the files. Mode runs twice: before
  // Region it takes out the card's overshoot behind a big step, after it the
  // mixed pixels Region left at the outlines.
  if (analogueSource_ && sc.nativeSpan > 0.0f && !turned && hdrTransfer_ == Transfer::Sdr) {
    static const int kStages[] = {1, 2, 4, 3, 4, 5};
    // The PAL line averaging is undone where the carrier is PAL's 4.43 MHz.
    sc.grid[3] = carrierSamples_ < 3.4 ? 1 : 0;
    passes_->RebuildGrid(sc, std::max(1, (int)std::lround(pitch)), kStages,
                         (int)std::size(kStages));
    sc.grid[3] = 0;
  }
  if (image.filter == ScaleFilter::FsrEasuRcas) {
    const float sharpness = Clamp(image.sharpen, 0.0f, 1.0f);
    if (sharpness > 0.0f) {
      ScaleParams easu = sc;
      easu.filter = (int32_t)ScaleFilter::FsrEasu;
      easu.sharpen = 0.0f;
      easu.passthrough = 1;
      easu.outputHdr = 0;
      easu.procAmp = 0;
      easu.scanlines = 0.0f;
      easu.mask = 0;
      easu.maskStrength = 0.0f;
      easu.compareSplit = -1.0f;
      const PassImage scratch = PassImage::FsrScratchHalf;
      if (passes_->Deliver(scratch, dstW, dstH, easu)) {
        sc.srcSize[0] = (float)dstW;
        sc.srcSize[1] = (float)dstH;
        sc.filter = kRcasFilter;
        sc.sharpen = 0.0f;
        sc.nativeSpan = 0.0f;
        sc.nativeOffset = 0.0f;
        sc.nativeKernel[0] = sc.nativeKernel[1] = sc.nativeKernel[2] = sc.nativeKernel[3] = 0.0f;
        sc.nativeKernel[4] = sc.nativeKernel[5] = sc.nativeKernel[6] = sc.nativeKernel[7] = 0.0f;
        sc.grid[0] = sc.grid[1] = sc.grid[2] = sc.grid[3] = 0;
        PopulateFsrRcasConstants(sharpness, sc.rcasCon);
        passes_->ScaleToScreen(sc, videoRect_.left, videoRect_.top, dstW, dstH);
        return;
      }
    }
    // At zero sharpness (or if the reusable scratch target cannot be made),
    // EASU remains available and no second pass or generic sharpen is run.
    sc.filter = (int32_t)ScaleFilter::FsrEasu;
    sc.sharpen = 0.0f;
  }
  passes_->ScaleToScreen(sc, videoRect_.left, videoRect_.top, dstW, dstH);
}

}  // namespace cap
