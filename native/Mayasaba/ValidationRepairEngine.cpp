#include "ValidationRepairEngine.h"

#include "CanonicalJson.h"
#include "NativeIds.h"
#include "Sha256Hex.h"

#ifdef _WIN32
#include <windows.h>
#endif

#include <algorithm>
#include <cctype>
#include <fstream>
#include <iostream>
#include <sstream>
#include <unordered_set>

namespace mayasaba::validation
{
    namespace
    {
        namespace fs = std::filesystem;

        std::string ToLowerAscii(std::string_view text)
        {
            std::string out;
            out.reserve(text.size());
            for (char c : text)
            {
                if (c >= 'A' && c <= 'Z') out.push_back(static_cast<char>(c - 'A' + 'a'));
                else out.push_back(c);
            }
            return out;
        }

        bool IsValidUtf8NoBom(std::string_view bytes, std::string& errorEn)
        {
            if (bytes.size() >= 3 &&
                static_cast<unsigned char>(bytes[0]) == 0xEF &&
                static_cast<unsigned char>(bytes[1]) == 0xBB &&
                static_cast<unsigned char>(bytes[2]) == 0xBF)
            {
                errorEn = "UTF-8 BOM is forbidden.";
                return false;
            }
            std::size_t i = 0;
            while (i < bytes.size())
            {
                unsigned char lead = static_cast<unsigned char>(bytes[i]);
                if (lead < 0x80) { ++i; continue; }
                std::size_t len = 0;
                std::uint32_t cp = 0;
                std::uint32_t minCp = 0;
                if ((lead & 0xE0) == 0xC0)      { len = 2; cp = lead & 0x1F; minCp = 0x80; }
                else if ((lead & 0xF0) == 0xE0) { len = 3; cp = lead & 0x0F; minCp = 0x800; }
                else if ((lead & 0xF8) == 0xF0) { len = 4; cp = lead & 0x07; minCp = 0x10000; }
                else { errorEn = "Invalid UTF-8 lead byte."; return false; }
                if (i + len > bytes.size()) { errorEn = "Truncated UTF-8 sequence."; return false; }
                for (std::size_t k = 1; k < len; ++k)
                {
                    unsigned char cont = static_cast<unsigned char>(bytes[i + k]);
                    if ((cont & 0xC0) != 0x80) { errorEn = "Invalid UTF-8 continuation byte."; return false; }
                    cp = (cp << 6) | (cont & 0x3F);
                }
                if (cp < minCp || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
                {
                    errorEn = "Overlong or out-of-range UTF-8 code point.";
                    return false;
                }
                i += len;
            }
            return true;
        }

        bool HasOnlyApprovedEnglishBytes(std::string_view text, std::string& errorEn)
        {
            if (!IsValidUtf8NoBom(text, errorEn)) return false;

            std::size_t i = 0;
            while (i < text.size())
            {
                unsigned char c = static_cast<unsigned char>(text[i]);
                if (c == '\t' || c == '\n' || c == '\r' || (c >= 0x20 && c <= 0x7E))
                {
                    ++i;
                    continue;
                }
                // Approved English typography: NBSP (U+00A0) and General Punctuation U+2010..U+202F
                if (c == 0xC2 && i + 1 < text.size() && static_cast<unsigned char>(text[i + 1]) == 0xA0)
                {
                    i += 2;
                    continue;
                }
                if (c == 0xE2 && i + 2 < text.size() &&
                    static_cast<unsigned char>(text[i + 1]) == 0x80 &&
                    static_cast<unsigned char>(text[i + 2]) >= 0x90 &&
                    static_cast<unsigned char>(text[i + 2]) <= 0xAF)
                {
                    i += 3;
                    continue;
                }
                errorEn = "Non-English or non-ASCII characters detected (non-Latin script, accented letter, or control byte).";
                return false;
            }
            return true;
        }

        std::unordered_set<std::string_view> const& EnglishLexicon()
        {
            static std::unordered_set<std::string_view> const kWords = []
            {
                static constexpr std::string_view kRaw =
                    // Determiners, pronouns, conjunctions, prepositions, auxiliaries
                    "a an the this that these those i you he she it we they me him her us them my your his its "
                    "our their mine yours hers ours theirs myself yourself himself herself itself ourselves themselves "
                    "who whom whose which what when where why how whoever whatever whichever whether either neither "
                    "each every all any some none both few many much more most less least several other another such "
                    "same own only one two three four five six seven eight nine ten eleven twelve thirteen fourteen "
                    "fifteen sixteen seventeen eighteen nineteen twenty thirty forty fifty sixty seventy eighty ninety "
                    "hundred thousand million billion zero first second third fourth fifth sixth seventh eighth ninth "
                    "tenth last next final initial primary secondary "
                    "of in on at to for with from by about into through during before after above below between under "
                    "over up down out off across against along among around behind beyond near since until while as "
                    "than like per via within without upon toward towards "
                    "and or but nor yet so because although though if unless whereas once even still also then too "
                    "very quite rather almost just already soon now here there everywhere nowhere somewhere anywhere "
                    "always never often sometimes usually generally "
                    "be am is are was were been being have has had having do does did doing done will would shall "
                    "should can could may might must ought need dare "
                    "not no yes true false null none ok okay "
                    // Common verbs
                    "accept achieve act add address adjust admit adopt advance affect agree allow alter analyze "
                    "announce answer appear apply approve argue arrange arrive ask assert assess assign assist assume "
                    "attach attempt attend authorize avoid await balance base become begin behave believe belong "
                    "bind block break bring build calculate call cancel capture carry cause cease certify change "
                    "check choose cite claim clarify clean clear close collect combine come command comment commit "
                    "compare compete compile complete compose compute conclude conduct confirm conflict connect "
                    "consider consist construct consult consume contain continue contrast contribute control convert "
                    "copy correct cost count cover create criticize critique cross cut deal decide declare decline "
                    "decrease deduce deduplicate defeat defend defer define delay delegate delete deliver demonstrate "
                    "deny depend derive describe design desire destroy detail detect determine develop diagnose "
                    "differ direct disagree discard disclose discover discuss dispatch display distinguish distribute "
                    "divide do document double download draft drain draw drive drop duplicate earn edit educate "
                    "effect eliminate embed emit emphasize enable enclose encounter encourage end enforce engage "
                    "enhance ensure enter enumerate equal equip escape establish estimate evaluate examine exceed "
                    "except exclude execute exercise exhaust exist expand expect experience explain explore expose "
                    "express extend extract face fail fall favor feature feed feel fence fetch fight figure file "
                    "fill filter finalize find finish fit fix flag flow focus follow forbid force forget form "
                    "format formulate forward found frame freeze fulfill function gain gather generate get give go "
                    "govern grant group grow guarantee guard guess guide halt handle hang happen harm hash have "
                    "head hear help hesitate hide highlight hinder hold hope host identify ignore illustrate imagine "
                    "implement imply import impose improve include incorporate increase incur indicate infer inform "
                    "inherit inhibit initiate inject injure input inquire insert inspect install instruct integrate "
                    "intend interact interest interpret interrupt intervene introduce invalidate invent invest "
                    "investigate invite invoke involve isolate issue join judge jump justify keep key kill know "
                    "label lack land last launch lay lead learn leave lend let lie lift limit link list listen "
                    "live load locate lock log look lose lower maintain make manage manufacture map mark mask "
                    "match matter mean measure mediate meet mention merge migrate minimize miss mitigate mix model "
                    "modify monitor mount move name narrow navigate need negate negotiate normalize note notice "
                    "notify number obey object observe obtain occur offer omit open operate optimize order organize "
                    "originate output overclaim overcome overflow overlap override overtake owe own pack package "
                    "pair parse part participate pass pause pay perform permit persist pick pin place plan play "
                    "please point poison polish poll populate pose position possess post postpone pour practice "
                    "precede predict prefer prepare present preserve press presume pretend prevail prevent print "
                    "prioritize probe proceed process produce profile program progress prohibit project promise "
                    "promote prompt proof propose protect protest prove provide publish pull purge pursue push put "
                    "qualify quantify query queue quit quote raise range rank rate reach react read realize "
                    "reapply reason rebuild recall receive reconcile reconstruct record recover recreate redact "
                    "reduce refer reference refine reflect reform refuse regain register regress regret reject "
                    "relate release rely remain remember remind remove rename renew repair repeat replace replay "
                    "reply report represent reproduce request require rescue research resemble reserve reset reside "
                    "resign resist resolve respect respond rest restore restrict result resume retain retire "
                    "retrieve retry return reveal reverse review revise revoke rewrite ride ring rise risk roll "
                    "rotate route rule run rush safeguard sail satisfy save say scale scan scatter schedule score "
                    "scratch screen seal search secure see seek seem select sell send sense separate sequence serve "
                    "set settle shade shake shape share shed shift shine shoot shop short should show shrink shut "
                    "side sign signal simplify simulate sit situate size sketch skip sleep slice slide slip slow "
                    "small smile smooth snap solve sort sound source span spare speak specify speed spell spend "
                    "spin split spoil sponsor spot spread spring square stabilize stack stage stamp stand standard "
                    "start state stay steady steal steer step stick stop store strain stream strengthen stress "
                    "stretch strict strike string strip strive structure struggle study stuff submit subscribe "
                    "succeed suffer suggest suit summarize supercede supersede supply support suppose suppress "
                    "surface surge surprise surround survey survive suspect suspend sustain swallow swear sweep "
                    "swell swim swing switch symbolize synchronize synthesize system "
                    "table tackle tag take talk target task taste teach team tear tell tend term terminate test "
                    "thank think threaten throw thrust tick tie tighten tilt time tip title toggle tolerate tone "
                    "top total touch tour trace track trade train transfer transform translate transmit transport "
                    "trap travel treat tree trend trial trick trigger trim trip trouble trust try tune turn "
                    "twist type uncover undergo underlie understand undertake undo unfold unify unite unlock "
                    "unpack update upgrade uphold upload urge use utilize validate value vanish vary verify view "
                    "violate visit visualize voice void volunteer vote wait wake walk want warn warrant wash "
                    "waste watch water wave weaken wear weave weigh welcome win wind wipe wire wish withdraw "
                    "withhold witness wonder work worry wrap write yield zone "
                    // Common nouns, adjectives, domain & technical English vocabulary
                    "able abstract academic acceptance access accident account accuracy accurate achievement "
                    "acknowledgement acquisition across action active activity actor actual adapter addition "
                    "additional adequate adjustment administration admission adult advance advantage adverse advice "
                    "affair agency agent aggregate agreement ahead aid aim air alert algorithm alias alignment "
                    "allocation allowance alone alpha already alternative always ambiguity ambiguous amount "
                    "analysis analyst anchor ancient angle animal anniversary annual answer anticipation anxiety "
                    "anybody anyone anything anyway anywhere apart apartment apparent appeal appearance appendix "
                    "application applied apply appointment approach appropriate approval approved april arbitrary "
                    "architecture archive area argument arm army around arrangement array arrival arrow art "
                    "article artifact artificial artist aside aspect assembly assertion assessment asset "
                    "assignment assistance assistant associate association assumption assurance atmosphere atom "
                    "atomic attach attachment attack attempt attendance attention attitude attorney attraction "
                    "attribute audience audit august author authority auto automatic autonomous availability "
                    "available average award aware awareness away awesome awful axis "
                    "back background backup bad badge bag balance ball ban band bank bar bare barrier base "
                    "baseline basic basis basket batch bath battery battle bay beach beam bean bear beast beat "
                    "beautiful beauty bed bedroom bee beef beer before begin beginning behavior behind belief "
                    "bell belong below belt bench bend beneath benefit beside best bet better beyond bias "
                    "bicycle bid big bike bill bin binary bind binding biology bird birth bit bite black blade "
                    "blame blank blanket blast blend bless blind block blog blood bloom blow blue board boat "
                    "body boil bold bolt bomb bond bone bonus book boom boost boot border bore born borrow "
                    "boss both bother bottle bottom bounce bound boundary bow bowl box boy brain branch brand "
                    "brave bread break breakfast breast breath breed brick bridge brief bright brilliant bring "
                    "broad broadcast broken bronze brother brown brush bubble bucket budget buffer bug build "
                    "builder building bulk bullet bunch bundle burden bureau burn burst bury bus bush business "
                    "busy butter button buy buyer buzz byte "
                    "cab cabin cabinet cable cache cage cake calculate calculation calendar call calm camera "
                    "camp campaign campus can canal cancel candidate candle candy canvas cap capability capable "
                    "capacity cape capital captain capture car carbon card care career careful careless cargo "
                    "carpet carrier carry cart case cash cast castle cat catalog catch category cause caution "
                    "cave cease ceiling celebrate celebration cell center central century ceremony certain "
                    "certainty certificate chain chair chairman challenge chamber champion chance change channel "
                    "chaos chapter character characteristic charge charity charm chart charter chase cheap check "
                    "cheek cheer cheese chef chemical chemistry chest chicken chief child childhood chin chip "
                    "chocolate choice choir choose chop chord chorus chosen chrome chronic chunk church circle "
                    "circuit circumstance cite citizen city civil claim clamp clan clap clarify clarity clash "
                    "class classic classification classify clause clay clean clear clerk clever click client "
                    "cliff climate climb clinic clip clock clone close closed closer closest cloth clothes cloud "
                    "club clue cluster coach coal coast coat code coefficient coffee coil coin cold collapse "
                    "collar colleague collect collection collective collector college collision colony color "
                    "column combat combination combine come comedy comfort command commander comment commerce "
                    "commercial commission commit commitment committee common communicate communication community "
                    "compact company compare comparison compete competition competitive competitor compile "
                    "compiler complain complaint complete completion complex complexity compliance compliant "
                    "complicate component compose composite composition compound comprehensive compress compromise "
                    "compute computer conceal concentrate concept concern concert conclude conclusion concrete "
                    "concurrent condition conduct cone confer conference confess confidence confident confine "
                    "confinement confirm confirmation conflict conform confront confuse confusion connect "
                    "connection conquer conscience conscious consciousness consensus consent consequence "
                    "conservative consider considerable consideration consist consistent console consolidate "
                    "constant constitute constrain constraint construct construction consult consultant consume "
                    "consumer consumption contact contain container contaminate contemplate contemporary content "
                    "contest context continent continue continuity continuous contract contradict contradiction "
                    "contrary contrast contribute contribution control controller controversy convenience "
                    "convenient convention conventional conversation convert convey convince cook cookie cool "
                    "cooperate cooperation coordinate coordination cop cope copper copy copyright cord core corn "
                    "corner corporate corporation correct correction correlate correspond corridor cost cottage "
                    "cotton couch could council counsel count counter counterpart country county couple courage "
                    "course court cousin cover coverage cow crack craft crash crawl crazy cream create creation "
                    "creative creator creature credit creek crew cricket crime criminal crisis crisp criterion "
                    "criteria critic critical criticism critique crop cross crowd crown crucial crude cruel "
                    "cruise crush cry crystal cube cue cultural culture cup cupboard cure curiosity curious "
                    "current currently curriculum curse curtain curve custom customer cut cute cycle "
                    "dad daily damage damp dance danger dangerous dare dark darkness data database date daughter "
                    "dawn day dead deadline deadly deal dealer dear death debate debt decade decay december "
                    "decent decide decision deck declare decline decorate decrease dedicate deep defeat defend "
                    "defender defense defensive deficit define definite definitely definition degree delay "
                    "delegate delete deletion deliberate delicate delight deliver delivery demand democracy "
                    "democrat democratic demonstrate demonstration denial dense density deny depart department "
                    "departure depend dependent deposit depress depression depth derive describe description "
                    "desert deserve design designer desirable desire desk despair desperate despite destination "
                    "destroy destruction detail detailed detect detection detector determine develop developer "
                    "development device devil devote dialogue diamond diary dictate dictionary die diet differ "
                    "difference different difficult difficulty dig digest digital dignity dilemma dimension "
                    "diminish dine dinner dip direct direction directly director directory dirt dirty disable "
                    "disagree disagreement disappear disappoint disappointment disaster disc discard discipline "
                    "disclose disclosure disconnect discount discourage discover discovery discrete discrimination "
                    "discuss discussion disease dish disk dismiss disorder dispatch display dispose disposition "
                    "dispute disrupt distance distant distinct distinction distinguish distribute distribution "
                    "district disturb dive diverse diversity divide dividend division divorce do dock doctor "
                    "doctrine document documentation dog dollar domain domestic dominant dominate donate donation "
                    "done donor door dose dot double doubt down downtown dozen draft drag drain drama dramatic "
                    "draw drawer drawing dream dress drift drill drink drive driver drop drought drown drug "
                    "drum dry duck due dull dumb dump duplicate durable duration during dust duty dwarf "
                    "dynamic each eager ear early earn earth ease easily east eastern easy eat echo economic "
                    "economics economy edge edition editor educate education educator effect effective effectively "
                    "effectiveness efficiency efficient effort egg eight eighteen eighth eighty either elaborate "
                    "elbow elder elect election electric electrical electricity electronic element elementary "
                    "elephant elevate elevation eleven eligible eliminate elite else elsewhere email embarrass "
                    "embassy embed embrace emerge emergency emission emit emotion emotional emphasis emphasize "
                    "empire employ employee employer employment empty enable enclose encounter encourage end "
                    "endless endorse endure enemy energy enforce enforcement engage engagement engine engineer "
                    "engineering english enhance enjoy enormous enough ensure enter enterprise entertain entertainment "
                    "enthusiasm entire entirely entitle entity entrance entry envelope environment environmental "
                    "envy episode epoch equal equally equation equip equipment equivalent era erase error escape "
                    "especially essay essence essential essentially establish establishment estate estimate "
                    "eternal ethic ethical ethnic evaluate evaluation even evening event eventually ever every "
                    "everybody everyday everyone everything everywhere evidence evident evil evoke evolution "
                    "evolve exact exactly exam examine example exceed excellent except exception exceptional "
                    "excess excessive exchange excite excitement exclude exclusion exclusive excuse execute "
                    "execution executive exercise exhaust exhibit exhibition exist existence existing exit expand "
                    "expansion expect expectation expense expensive experience experiment experimental expert "
                    "expertise explain explanation explicit explicitly explode exploit explore exploration "
                    "explosion export expose exposure express expression extend extension extensive extent "
                    "external extra extract extraordinary extreme extremely eye "
                    "fabric face facility fact factor factory faculty fade fail failure faint fair fairly faith "
                    "fall false fame familiar family famous fan fancy far fare farm farmer fashion fast fat "
                    "fatal fate father fatigue fault favor favorite fear feasible feast feather feature february "
                    "federal fee feed feedback feel feeling fellow female fence festival fetch fever few fiber "
                    "fiction field fierce fifteen fifth fifty fight figure file fill film filter final finally "
                    "finance financial find finding fine finger finish finite fire firm firmly first fiscal fish "
                    "fist fit fitness five fix fixed fixpoint flag flame flash flat flavor flaw flee fleet flesh "
                    "flexibility flexible flight flip float flock flood floor flour flow flower fluid flush fly "
                    "foam focus fog fold folk follow following fond food fool foot football forbid force "
                    "forecast foreign forest forever forget forgive fork form formal format formation former "
                    "formerly formula formulate forth fortunate fortunately fortune forty forward fossil foster "
                    "found foundation founder fountain four fourteen fourth fox fraction fragile fragment frame "
                    "framework frank frankly fraud free freedom freely freeze french frequent frequently fresh "
                    "friday friend friendly friendship frighten frog from front frontier frost frown frozen "
                    "fruit frustrate frustration fry fuel fulfill full fully fun function functional fund "
                    "fundamental funding funeral funny fur furious furnace furnish furniture further furthermore "
                    "fury fuse fusion future "
                    "gain galaxy gallery game gang gap garage garbage garden garlic gas gasp gate gather "
                    "gauge gaze gear gender gene general generally generate generation generator generous "
                    "genetic genius gentle gentleman gently genuine geometry gesture get ghost giant gift "
                    "gifted girl give glad glance glass glimpse global globe gloom glory glove glow glue go "
                    "goal goat god gold golden golf good goodbye goods goose govern governance government "
                    "governor grab grace grade gradual gradually graduate grain grand grandfather grandmother "
                    "grant grape graph grasp grass grateful grave gravity gray great greatly greed green greet "
                    "greeting grey grid grief grill grim grin grind grip groan grocery groom groove ground "
                    "group grow growth guarantee guard guess guest guidance guide guideline guilt guilty guitar "
                    "gun gut guy gym "
                    "habit habitat hack hail hair half hall halt hammer hand handful handle handsome hang happen "
                    "happiness happy harbor hard hardly hardware harm harmony harsh harvest haste hat hatch hate "
                    "haul have hazard he head header heading headline headquarters heal health healthy heap hear "
                    "hearing heart heat heaven heavily heavy heel height heir helicopter hell hello helmet help "
                    "helpful helpless hemisphere hence her herb herd here heritage hero hesitate hesitation "
                    "hidden hide high highlight highly highway hill him himself hint hip hire his historian "
                    "historic historical history hit hobby hold holder hole holiday hollow holy home homeless "
                    "homework honest honestly honesty honey honor hook hope hopeful hopefully hopeless horizon "
                    "horn horror horse hospital host hostage hostile hot hotel hour house household housing how "
                    "however huge human humanity humble humor hundred hunger hungry hunt hunter hurdle hurry "
                    "hurt husband hydrogen hypothesis "
                    "ice idea ideal identical identification identify identity ideology idiom idle if ignore ill "
                    "illegal illness illustrate illustration image imagination imagine immediate immediately "
                    "immense immune impact implement implementation implication imply import importance "
                    "important impose impossible impress impression impressive improve improvement impulse in "
                    "incentive inch incident include including income incorporate increase increasing "
                    "increasingly incredible indeed independence independent index indicate indication indicator "
                    "individual industrial industry inevitable inevitably infant infect infection infer inference "
                    "inflation influence inform information infrastructure ingredient inhabit inherent inherit "
                    "initial initially initiate initiative inject injection injure injury ink inner innocent "
                    "innovation input inquiry insect insert inside insight insist inspect inspection inspector "
                    "inspiration inspire install installation instance instant instead instinct institute "
                    "institution instruct instruction instructor instrument insufficient insult insurance intact "
                    "integrate integration integrity intellect intellectual intelligence intelligent intend "
                    "intense intensity intent intention interact interaction interest interesting interfere "
                    "interior internal international internet interpret interpretation interrupt interval "
                    "intervene intervention interview intimate into introduce introduction invade invasion "
                    "invent invention invest investigate investigation investigator investment investor invisible "
                    "invite involve involvement iron irony irrelevant island isolate isolated isolation issue it "
                    "item its itself "
                    "jacket jail jam january jar jaw jazz jealous jeans jet jewel job join joint joke journal "
                    "journey joy judge judgment juice july jump june jungle junior jury just justice justify "
                    "keen keep kernel kettle key keyboard kick kid kill killer kilogram kilometer kind kindly "
                    "kindness king kingdom kiss kit kitchen knee kneel knife knight knock knot know knowledge "
                    "known "
                    "lab label labor laboratory lack ladder lady lake lamb lamp land landing landlord landmark "
                    "landscape lane language lap large largely laser last late lately later latest latter laugh "
                    "laughter launch laundry law lawn lawsuit lawyer lay layer layout lazy lead leader "
                    "leadership leading leaf league leak lean leap learn learned learning lease least leather "
                    "leave lecture left leg legacy legal legend legislation legitimate leisure lemon lend "
                    "length lens less lesson let letter level lever liability liberal liberty library license "
                    "lick lid lie life lift light lighten lightly lightning like likely likewise limb limit "
                    "limitation limited line linear linen linger link lion lip liquid list listen listener "
                    "literal literally literary literature little live lively liver living load loan lobby local "
                    "locate location lock lodge log logic logical lonely long look loop loose loosen lord lose "
                    "loss lost lot loud lounge love lovely lover low lower loyal loyalty luck lucky luggage "
                    "lump lunch lung luxury "
                    "machine machinery mad madam magazine magic magnetic magnificent maid mail main mainly "
                    "maintain maintenance major majority make maker makeup male mall mammal man manage "
                    "management manager mandate mandatory manifest manipulate manner manual manufacture "
                    "manufacturer many map marathon march margin marine mark markdown marker market marketing "
                    "marriage married marry marsh mask mass massive master match mate material math matter "
                    "mature maximum may maybe mayor me meal mean meaning meaningful means meanwhile measure "
                    "measurement meat mechanic mechanical mechanism medal media mediate mediation medical "
                    "medicine medium meet meeting melody melt member membership memory mental mention menu "
                    "merchant mere merely merge merit mess message messenger metal metaphor meter method "
                    "methodology metric metrics metropolitan mice micro middle midnight might mild mile military "
                    "milk mill million mind mine mineral minimal minimize minimum minister ministry minor "
                    "minority minus minute miracle mirror misery miss missile missing mission mistake mix "
                    "mixed mixture mobile mode model moderate modern modest modify module moist moisture mold "
                    "molecule moment momentum monday money monitor monkey monster month monthly mood moon moral "
                    "more moreover morning mortal mortgage most mostly mother motion motivate motivation motive "
                    "motor mount mountain mouse mouth move movement movie much mud multiple multiply murder "
                    "muscle museum mushroom music musical musician must mutual my myself mystery myth "
                    "nail naive naked name namely narrative narrow nation national native natural naturally "
                    "nature naval navigate navigation near nearby nearly neat necessary necessarily necessity "
                    "neck need negative neglect negotiate negotiation neighbor neighborhood neither nerve "
                    "nervous nest net network neutral never nevertheless new newly news newspaper next nice "
                    "night nightmare nine nineteen ninety ninth nitrogen no noble nobody nod noise noisy none "
                    "nonetheless nonsense noon nor norm normal normally north northern nose not notable notably "
                    "note notebook nothing notice notion noun novel november now nowadays nowhere nuclear "
                    "number numerous nurse nut "
                    "oak obey object objection objective obligation oblige obscure observation observe observer "
                    "obstacle obtain obvious obviously occasion occasional occasionally occupation occupy occur "
                    "occurrence ocean october odd odds of off offend offense offensive offer office officer "
                    "official offset often oil okay old olive olympic omit on once one onion online only onto "
                    "open opening openly operate operation operational operator opinion opponent opportunity "
                    "oppose opposite opposition opt optic optimal optimize option optional or oral orange orbit "
                    "orchestra orchestrator order ordinary organ organic organization organize orientation "
                    "origin original originally other otherwise ought our ours ourselves out outcome outdoor "
                    "outer outfit outlet outline output outrage outside outstanding oven over overall overcome "
                    "overflow overhead overlap overlook overnight override oversee oversight overtime overview "
                    "overwhelm owe own owner ownership oxygen "
                    "pace pack package packet pad page pain painful paint painter painting pair palace pale "
                    "palm pan panel panic pant paper parade paragraph parallel parameter parcel parent park "
                    "parking parliament part partial partially participate participation particle particular "
                    "particularly partly partner partnership party pass passage passenger passion passive past "
                    "paste pat patch path pathetic patience patient pattern pause pave paw pay payment peace "
                    "peaceful peak peanut pear peasant peculiar pedal peek peel peer pen penalty pencil "
                    "pending penetrate penguin penny people pepper per perceive percent percentage perception "
                    "perfect perfectly perform performance perhaps period permanent permission permit persist "
                    "persistence persistent person personal personality personally personnel perspective "
                    "persuade pet phase phenomenon philosophy phone photo photograph phrase physical physically "
                    "physician physics piano pick picture pie piece pig pile pill pillow pilot pin pinch pine "
                    "pink pint pioneer pipe pit pitch pity pixel pizza place plain plan plane planet planning "
                    "plant plastic plate platform play player please pleasure pledge plenty plot plow plug "
                    "plunge plus pocket poem poet poetry point poison pole police policy polish polite "
                    "political politician politics poll pollute pollution pond pool poor pop popular "
                    "population porch pork port portable portal portion portrait pose position positive possess "
                    "possession possibility possible possibly post poster pot potato potential potentially "
                    "pottery pound pour poverty powder power powerful practical practically practice praise "
                    "pray prayer preach precede precedent precious precise precisely precision predict "
                    "prediction prefer preference pregnant prejudice preliminary premier premise premium "
                    "prepare prepared prescription presence present presentation preserve president press "
                    "pressure presumably presume pretend pretty prevail prevent previous previously price "
                    "pride priest primarily primary prime primitive prince princess principal principle print "
                    "printer prior priority prison prisoner privacy private privilege prize probable probably "
                    "probe problem procedure proceed process processor proclaim produce producer product "
                    "production productive productivity profession professional professor profile profit program "
                    "programmer progress progressive prohibit project projection prominent promise promote "
                    "promotion prompt promptly prone pronounce proof proper properly property proportion "
                    "proposal propose prose prospect protect protection protective protein protest protocol proud "
                    "prove provenance provide provider province provision provoke proxy psychological "
                    "psychology pub public publication publicly publish publisher pull pulse pump punch punish "
                    "punishment pupil purchase pure purely purple purpose purse pursue pursuit push put puzzle "
                    "qualify quality quantify quantity quarter queen query quest question quick quickly quiet "
                    "quietly quit quite quote "
                    "rabbit race racial rack radar radiation radical radio rage raid rail railroad rain rainbow "
                    "raise rake rally ranch random range rank rapid rapidly rare rarely rat rate rather ratio "
                    "rational raw ray reach react reaction read reader readiness reading ready real realistic "
                    "reality realize really realm rear reason reasonable reasonably rebel rebellion rebuild "
                    "recall receipt receive recent recently reception recipe recipient recognize recommend "
                    "recommendation reconcile record recovery recruit red reduce reduction refer reference "
                    "reflect reflection reform refrain refresh refrigerator refuge refugee refund refuse "
                    "refusal regard regarding regardless regime region regional register registry regret "
                    "regular regularly regulate regulation reinforce reject rejection relate relation "
                    "relationship relative relatively relax release relevant reliable relief relieve religion "
                    "religious reluctant rely remain remainder remaining remains remark remarkable remedy "
                    "remember remind remote removal remove render renew rent repair repeat repeated repeatedly "
                    "replace replacement replay reply report reporter represent representation representative "
                    "reproduce reproduction republic republican reputation request require requirement rescue "
                    "research researcher resemble reservation reserve reservoir reside residence resident "
                    "resign resist resistance resolution resolve resort resource respect respective "
                    "respectively respond response responsibility responsible rest restaurant restore restrain "
                    "restraint restrict restriction result resume retail retain retention retire retirement "
                    "retreat retrieve retry return reveal revenge revenue reverse review revise revision "
                    "revive revolt revolution revolutionary reward rhythm rib ribbon rice rich rid ride rider "
                    "ridge rifle right rigid rim ring riot rip ripe rise risk ritual rival river road roar "
                    "roast rob robe robot rock rocket rod role roll roof room root rope rose rot rotate "
                    "rotation rough roughly round route routine row royal rub rubber rubbish rude rug ruin "
                    "rule ruler rumor run runner rural rush rust "
                    "sack sacred sad sadness safe safely safety sail sailor saint sake salad salary sale "
                    "salesperson salmon salt same sample sanction sand sandwich satellite satisfaction "
                    "satisfactory satisfy saturday sauce saucer save saving saw say scale scan scandal "
                    "scare scared scarce scarcely scatter scenario scene schedule schema scheme scholar "
                    "scholarship school science scientific scientist scope score scorn scout scramble scrap "
                    "scrape scratch scream screen screening script scroll scrub sculpture sea seal seam "
                    "search season seat second secondary secret secretary section sector secure security see "
                    "seed seek seem segment seize seldom select selection self sell seller senate senator "
                    "send senior sense sensible sensitive sentence separate separately separation september "
                    "sequence series serious seriously servant serve server service session set setting "
                    "settle settlement seven seventeen seventh seventy several severe severely sew sex sexual "
                    "shade shadow shaft shake shall shallow shame shape share sharp sharply shatter shave "
                    "she shed sheep sheer sheet shelf shell shelter shepherd shield shift shine ship shirt "
                    "shock shoe shoot shop shopping shore short shortage shortly shot should shoulder shout "
                    "show shower shrink shrug shut shy sibling sick side sigh sight sign signal signature "
                    "significance significant significantly silence silent silk silly silver similar similarly "
                    "simple simply simulate simulation sin since sincere sing singer single sink sir sister "
                    "sit site situation six sixteen sixth sixty size skate skeleton sketch ski skill skilled "
                    "skin skip skirt skull sky slam slap slash slave sleep sleeve slice slide slight slightly "
                    "slim slip slope slot slow slowly small smart smash smell smile smoke smooth snack snake "
                    "snap snatch sneak sniff snow so soak soap soar soccer social society sock sodium soft "
                    "softly software soil solar soldier sole solely solemn solid solitary solution solve some "
                    "somebody somehow someone something sometimes somewhat somewhere son song soon "
                    "sophisticated sore sorrow sorry sort soul sound soup sour source south southern space "
                    "spade span spare spark speak speaker special specialist specialize species specific "
                    "specifically specify specimen spectacle spectacular spectrum speech speed spell spend "
                    "sphere spice spider spill spin spine spiral spirit spiritual spite splash split spoil "
                    "spokesperson sponge sponsor spontaneous spoon sport spot spouse spray spread spring "
                    "sprint spy square squeeze stable stack stadium staff stage stain stair stake stale stall "
                    "stamp stand standard standing star stare start state statement static station statistics "
                    "statue status stay steady steak steal steam steel steep steer stem step stereo stick "
                    "stiff still stimulate stimulus sting stir stitch stock stomach stone stool stoop stop "
                    "storage store storm story stout stove straight strain strand strange stranger strap "
                    "strategic strategy straw strawberry stray streak stream street strength strengthen stress "
                    "stretch strict strictly stride strike string strip stripe strive stroke strong strongly "
                    "structural structure struggle stub stubborn student studio study stuff stumble stump "
                    "stupid style subject subjective submit subsequent subsequently substance substantial "
                    "substantially substitute subtle subtract suburb succeed success successful successfully "
                    "such suck sudden suddenly sue suffer sufficient sufficiently sugar suggest suggestion "
                    "suicide suit suitable suite sum summarize summary summer summit sun sunday sunlight "
                    "sunny sunset sunshine super superb superior supermarket supervise supervision supervisor "
                    "supper supplement supply support supporter suppose supposed supposedly suppress supreme "
                    "sure surely surface surge surgeon surgery surplus surprise surprised surprising "
                    "surprisingly surrender surround survey survival survive survivor suspect suspend "
                    "suspicion suspicious sustain sustainable swallow swamp swan swap swarm sway swear sweat "
                    "sweater sweep sweet swell swift swim swing switch sword symbol symbolic sympathy symptom "
                    "synchronize synthesis synthesize system systematic "
                    "table tablet tackle tactic tag tail tailor take tale talent talk tall tame tan tank tap "
                    "tape target tariff task taste tax taxi tea teach teacher teaching team tear tease "
                    "technical technique technology tedious teen teenager telephone telescope television tell "
                    "temper temperature temple temporary tempt ten tenant tend tendency tender tennis tense "
                    "tension tent tenth term terminal terminate termination terms terrain terrible terribly "
                    "territory terror terrorism terrorist test testify testimony text textbook texture than "
                    "thank thanks thanksgiving that the theater their theirs them theme themselves then "
                    "theory therapy there thereafter thereby therefore thermal these thesis they thick thief "
                    "thigh thin thing think thinking third thirst thirsty thirteen thirty this thorough "
                    "thoroughly those though thought thousand thread threat threaten three threshold threw "
                    "thrill thrive throat throne through throughout throw thrust thumb thunder thursday thus "
                    "tick ticket tide tidy tie tiger tight tightly tile till tilt timber time timeline timely "
                    "timeout timer timestamp timing tin tiny tip tire tired tissue title to toast tobacco today "
                    "toe together toilet token tolerate tolerance toll tomato tomorrow ton tone tongue tonight "
                    "too tool toolchain tooth top topic torch tore torment tornado tortoise toss total totally "
                    "touch tough tour tourism tourist tournament toward towards towel tower town toxic toy "
                    "trace track tract trade tradition traditional traffic tragedy tragic trail train trainer "
                    "training trait traitor tram transaction transcript transfer transform transformation "
                    "transit transition translate translation transmission transmit transparent transport "
                    "transportation trap trash trauma travel tray tread treasure treasury treat treatment "
                    "treaty tree tremble tremendous trend trial triangle tribe trick tricky trigger trim "
                    "trip triple triumph trivial troop trophy tropical trouble troublesome trousers truck "
                    "true truly trumpet trunk trust truth try tube tuck tuesday tug tulip tumble tumor tune "
                    "tunnel turbine turkey turn turnover turtle tutor twelve twenty twice twin twist two type "
                    "typical typically tyrant "
                    "ugly ultimate ultimately umbrella unable unaware uncertain uncertainty uncle uncomfortable "
                    "uncover under undergo undergraduate underground underlie underline underlying undermine "
                    "understand understanding undertake undo undoubtedly uneasy unemployed unemployment "
                    "unexpected unexpectedly unfair unfortunately unhappy uniform unify union unique unit "
                    "unite united unity universal universe university unjust unknown unless unlike unlikely "
                    "unlimited unload unlock unnecessary unpack unpleasant unprecedented unreasonable "
                    "unrelated unreliable unresolved unsafe unsatisfactory unsigned unstable unsuccessful "
                    "until unto unusual unusually unwilling up update upgrade uphold upon upper upright "
                    "upset upside upstairs upward urban urge urgent us usage use used useful user usual "
                    "usually utility utilize utmost utter utterly "
                    "vacant vacation vacuum vague vain valid validate validation validity valley valuable "
                    "value valve van vanish vanity variable variant variation variety various vary vast "
                    "vegetable vehicle veil vein velocity velvet vendor venture verb verbal verdict verify "
                    "verifiable version versus vertical very vessel veteran via viable vibrant vice victim "
                    "victory video view viewer viewpoint vigor vigorous village villain vine vinegar violate "
                    "violation violence violent violet violin virtual virtually virtue virus visible visibly "
                    "vision visit visitor visual vital vitamin vivid vocabulary vocal voice void volcano "
                    "voltage volume voluntary volunteer vote voter vow vowel voyage vulnerable "
                    "wade wage wagon waist wait waiter wake walk wall wallet wander want war ward wardrobe "
                    "warehouse warm warmth warn warning warrant warrior wary wash waste watch water waterfall "
                    "wave wax way we weak weaken weakness wealth wealthy weapon wear weary weather weave "
                    "wedding wedge wednesday weed week weekend weekly weigh weight weird welcome welfare "
                    "well west western wet whale what whatever wheat wheel when whenever where whereas "
                    "whereby wherever whether which whichever while whilst whim whip whisper whistle white "
                    "who whoever whole wholesale wholly whom whose why wicked wide widely widen widespread "
                    "widow width wife wild wilderness wildlife will willing willingness willow win wind "
                    "window wine wing winner winter wipe wire wisdom wise wish wit witch with withdraw "
                    "withdrawal within without witness wolf woman wonder wonderful wood wooden wool word "
                    "work worker workflow working workload workout workplace works workshop world worm worn "
                    "worried worry worse worship worst worth worthless worthy would wound wrap wrath wreck "
                    "wrestle wrist write writer writing written wrong wrongly "
                    "yard yarn yawn year yearly yell yellow yes yesterday yet yield you young younger "
                    "youngest your yours yourself yourselves youth "
                    "zeal zebra zero zinc zip zone zoo ";

                std::unordered_set<std::string_view> set;
                std::size_t i = 0;
                while (i < kRaw.size())
                {
                    while (i < kRaw.size() && kRaw[i] == ' ') ++i;
                    std::size_t start = i;
                    while (i < kRaw.size() && kRaw[i] != ' ') ++i;
                    if (i > start) set.insert(kRaw.substr(start, i - start));
                }
                return set;
            }();
            return kWords;
        }

        bool IsKnownEnglishWord(std::string_view lowerWord)
        {
            if (lowerWord.empty()) return false;
            if (lowerWord.size() == 1 && lowerWord[0] >= 'a' && lowerWord[0] <= 'z') return true;
            auto const& lex = EnglishLexicon();
            if (lex.contains(lowerWord)) return true;

            // Strip common contractions / possessives
            if (lowerWord.size() > 2 && lowerWord.ends_with("'s"))
                return lex.contains(lowerWord.substr(0, lowerWord.size() - 2));
            if (lowerWord == "can't") return true;
            if (lowerWord == "won't") return true;
            if (lowerWord == "shan't") return true;
            if (lowerWord.size() > 3 && lowerWord.ends_with("n't"))
                return lex.contains(lowerWord.substr(0, lowerWord.size() - 3));
            if (lowerWord.size() > 3 && (lowerWord.ends_with("'ve") || lowerWord.ends_with("'ll") || lowerWord.ends_with("'re")))
                return lex.contains(lowerWord.substr(0, lowerWord.size() - 3));
            if (lowerWord.size() > 2 && lowerWord.ends_with("'d"))
                return lex.contains(lowerWord.substr(0, lowerWord.size() - 2));

            // Basic regular English inflection stems
            auto checkStem = [&](std::string_view suffix, std::string_view replacement) -> bool
            {
                if (lowerWord.size() <= suffix.size() + 2) return false;
                if (!lowerWord.ends_with(suffix)) return false;
                std::string candidate(lowerWord.substr(0, lowerWord.size() - suffix.size()));
                candidate.append(replacement);
                return lex.contains(candidate);
            };

            if (checkStem("ies", "y")) return true;
            if (checkStem("ied", "y")) return true;
            if (checkStem("es", "")) return true;
            if (checkStem("s", "")) return true;
            if (checkStem("ed", "")) return true;
            if (checkStem("ed", "e")) return true;
            if (checkStem("ing", "")) return true;
            if (checkStem("ing", "e")) return true;
            if (checkStem("ly", "")) return true;
            if (checkStem("ly", "le")) return true;
            if (checkStem("er", "")) return true;
            if (checkStem("er", "e")) return true;
            if (checkStem("est", "")) return true;
            if (checkStem("est", "e")) return true;
            if (checkStem("ness", "")) return true;
            if (checkStem("ment", "")) return true;
            if (checkStem("tion", "te")) return true;
            if (checkStem("tions", "te")) return true;
            if (checkStem("able", "")) return true;
            if (checkStem("able", "e")) return true;

            return false;
        }

        // Extracts prose words outside fenced ```...``` and inline `...` code spans.
        bool ValidateEnglishDocumentProse(std::string_view text,
                                          std::vector<std::string> const& allowedTokens,
                                          std::string& diagnosticEn)
        {
            if (text.empty())
            {
                diagnosticEn = "Text is empty; cannot certify English prose.";
                return false;
            }
            if (!HasOnlyApprovedEnglishBytes(text, diagnosticEn))
                return false;

            std::unordered_set<std::string> allowedLower;
            for (auto const& tok : allowedTokens)
            {
                allowedLower.insert(ToLowerAscii(tok));
            }

            // Strip fenced code blocks and inline backtick code spans
            std::string proseOnly;
            proseOnly.reserve(text.size());
            std::size_t i = 0;
            bool inFence = false;
            bool inInline = false;
            while (i < text.size())
            {
                if (!inInline && i + 2 < text.size() && text[i] == '`' && text[i + 1] == '`' && text[i + 2] == '`')
                {
                    inFence = !inFence;
                    proseOnly.push_back(' ');
                    i += 3;
                    continue;
                }
                if (!inFence && text[i] == '`')
                {
                    inInline = !inInline;
                    proseOnly.push_back(' ');
                    ++i;
                    continue;
                }
                if (!inFence && !inInline)
                    proseOnly.push_back(text[i]);
                ++i;
            }

            // Tokenize by whitespace
            std::size_t verifiedWords = 0;
            std::size_t pos = 0;
            while (pos < proseOnly.size())
            {
                while (pos < proseOnly.size() &&
                       (proseOnly[pos] == ' ' || proseOnly[pos] == '\t' ||
                        proseOnly[pos] == '\r' || proseOnly[pos] == '\n'))
                {
                    ++pos;
                }
                if (pos >= proseOnly.size()) break;
                std::size_t end = pos;
                while (end < proseOnly.size() &&
                       proseOnly[end] != ' ' && proseOnly[end] != '\t' &&
                       proseOnly[end] != '\r' && proseOnly[end] != '\n')
                {
                    ++end;
                }
                std::string_view rawTok(proseOnly.data() + pos, end - pos);
                pos = end;

                // Trim outer punctuation
                while (!rawTok.empty() &&
                       std::string_view(".,;:!?\"'()[]{}<>#*~_=").find(rawTok.front()) != std::string_view::npos)
                {
                    rawTok.remove_prefix(1);
                }
                while (!rawTok.empty() &&
                       std::string_view(".,;:!?\"'()[]{}<>#*~_=").find(rawTok.back()) != std::string_view::npos)
                {
                    rawTok.remove_suffix(1);
                }
                if (rawTok.empty()) continue;

                std::string lower = ToLowerAscii(rawTok);
                if (allowedLower.contains(lower))
                {
                    ++verifiedWords;
                    continue;
                }

                // Skip pure numbers / punctuation / URLs / paths / long hex digests
                if (lower.rfind("http://", 0) == 0 || lower.rfind("https://", 0) == 0) continue;
                if (lower.find('/') != std::string::npos || lower.find('\\') != std::string::npos) continue;

                bool hasAlpha = false;
                bool hasNonHex = false;
                for (char ch : lower)
                {
                    if (ch >= 'a' && ch <= 'z') hasAlpha = true;
                    if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) hasNonHex = true;
                }
                if (!hasAlpha) continue; // pure digits/symbols
                if (!hasNonHex && lower.size() >= 16) continue; // sha256/hex digest

                // Handle hyphenated words (e.g., "English-only", "read-only")
                if (lower.find('-') != std::string::npos)
                {
                    std::size_t hp = 0;
                    bool allPartsOk = true;
                    bool anyPart = false;
                    while (hp < lower.size())
                    {
                        std::size_t dash = lower.find('-', hp);
                        std::string_view part = (dash == std::string_view::npos)
                            ? std::string_view(lower).substr(hp)
                            : std::string_view(lower).substr(hp, dash - hp);
                        if (!part.empty())
                        {
                            anyPart = true;
                            bool digitsOnly = std::all_of(part.begin(), part.end(),
                                [](char ch) { return ch >= '0' && ch <= '9'; });
                            if (!digitsOnly && !allowedLower.contains(std::string(part)) && !IsKnownEnglishWord(part))
                            {
                                allPartsOk = false;
                                break;
                            }
                        }
                        if (dash == std::string_view::npos) break;
                        hp = dash + 1;
                    }
                    if (!anyPart || !allPartsOk)
                    {
                        diagnosticEn = "Non-English or unrecognized hyphenated term detected: '" + std::string(rawTok) + "'.";
                        return false;
                    }
                    ++verifiedWords;
                    continue;
                }

                // Handle slash/underscore identifiers only if allowed, otherwise fail closed on non-English words
                bool pureLettersOrApostrophe = true;
                for (char ch : lower)
                {
                    if (!((ch >= 'a' && ch <= 'z') || ch == '\''))
                    {
                        pureLettersOrApostrophe = false;
                        break;
                    }
                }
                if (!pureLettersOrApostrophe)
                {
                    diagnosticEn = "Unrecognized mixed token detected in English-only prose: '" + std::string(rawTok) + "'.";
                    return false;
                }

                if (!IsKnownEnglishWord(lower))
                {
                    diagnosticEn = "Non-English or unrecognized prose word detected: '" + std::string(rawTok) + "'.";
                    return false;
                }
                ++verifiedWords;
            }

            if (verifiedWords == 0)
            {
                diagnosticEn = "Document contains no verified English prose words.";
                return false;
            }
            diagnosticEn = "Verified English-only prose (" + std::to_string(verifiedWords) + " recognized token(s)).";
            return true;
        }

        bool ReadFileBytes(fs::path const& path, std::string& bytesOut, std::string& errorEn)
        {
            std::ifstream f(path, std::ios::binary);
            if (!f.is_open())
            {
                errorEn = "Could not open file for validation: " + evidence::PathToUtf8(path);
                return false;
            }
            std::ostringstream ss;
            ss << f.rdbuf();
            if (f.bad())
            {
                errorEn = "Read error while reading file: " + evidence::PathToUtf8(path);
                return false;
            }
            bytesOut = ss.str();
            return true;
        }

        std::string ComputeFailureSignature(std::string_view criterionId,
                                            FailureClass fc,
                                            std::string_view diagnostic)
        {
            std::string material;
            material.reserve(criterionId.size() + diagnostic.size() + 32);
            material.append(criterionId);
            material.push_back('|');
            material.append(FailureClassText(fc));
            material.push_back('|');
            material.append(diagnostic);
            return mayasaba::Sha256Hex(material).value_or(std::string(64, '0'));
        }

        std::string ComputeMatrixFailureSignature(AcceptanceEvidenceMatrix const& matrix)
        {
            std::string material;
            for (auto const& r : matrix.results)
            {
                if (r.blocking && r.verdict != CriterionVerdict::Pass && r.verdict != CriterionVerdict::NotApplicable)
                {
                    material += r.criterionId + ":" + CriterionVerdictText(r.verdict) + ":" + r.failureSignature + ";";
                }
            }
            if (matrix.conflicts.hasConflict)
                material += "CONFLICT:" + matrix.conflicts.reasonEn + ";";
            if (material.empty()) return "";
            return mayasaba::Sha256Hex(material).value_or("");
        }

        std::size_t CountFailingBlocking(AcceptanceEvidenceMatrix const& matrix)
        {
            std::size_t count = 0;
            for (auto const& r : matrix.results)
            {
                if (r.blocking && r.verdict != CriterionVerdict::Pass && r.verdict != CriterionVerdict::NotApplicable)
                    ++count;
            }
            return count;
        }

        std::string Excerpt(std::string_view s, std::size_t maxLen = 512)
        {
            if (s.size() <= maxLen) return std::string(s);
            return std::string(s.substr(0, maxLen)) + "...";
        }

        // Parses top-level JSON object keys from canonical UTF-8 JSON bytes.
        bool ExtractTopLevelJsonKeys(std::string_view canonicalJson,
                                     std::vector<std::string>& keysOut,
                                     std::string& errorEn)
        {
            keysOut.clear();
            std::size_t i = 0;
            auto skipWs = [&]
            {
                while (i < canonicalJson.size() &&
                       (canonicalJson[i] == ' ' || canonicalJson[i] == '\t' ||
                        canonicalJson[i] == '\r' || canonicalJson[i] == '\n'))
                {
                    ++i;
                }
            };
            auto parseString = [&](std::string& out) -> bool
            {
                if (i >= canonicalJson.size() || canonicalJson[i] != '"') return false;
                ++i;
                out.clear();
                while (i < canonicalJson.size())
                {
                    char c = canonicalJson[i++];
                    if (c == '"') return true;
                    if (c == '\\')
                    {
                        if (i >= canonicalJson.size()) return false;
                        char esc = canonicalJson[i++];
                        switch (esc)
                        {
                        case '"': out.push_back('"'); break;
                        case '\\': out.push_back('\\'); break;
                        case '/': out.push_back('/'); break;
                        case 'b': out.push_back('\b'); break;
                        case 'f': out.push_back('\f'); break;
                        case 'n': out.push_back('\n'); break;
                        case 'r': out.push_back('\r'); break;
                        case 't': out.push_back('\t'); break;
                        case 'u':
                            if (i + 4 > canonicalJson.size()) return false;
                            out.append("\\u");
                            out.append(canonicalJson.substr(i, 4));
                            i += 4;
                            break;
                        default:
                            return false;
                        }
                    }
                    else
                    {
                        out.push_back(c);
                    }
                }
                return false;
            };
            auto skipValue = [&](auto& self) -> bool
            {
                skipWs();
                if (i >= canonicalJson.size()) return false;
                char c = canonicalJson[i];
                if (c == '"')
                {
                    std::string tmp;
                    return parseString(tmp);
                }
                if (c == '{')
                {
                    ++i;
                    skipWs();
                    if (i < canonicalJson.size() && canonicalJson[i] == '}') { ++i; return true; }
                    for (;;)
                    {
                        skipWs();
                        std::string k;
                        if (!parseString(k)) return false;
                        skipWs();
                        if (i >= canonicalJson.size() || canonicalJson[i] != ':') return false;
                        ++i;
                        if (!self(self)) return false;
                        skipWs();
                        if (i < canonicalJson.size() && canonicalJson[i] == ',') { ++i; continue; }
                        if (i < canonicalJson.size() && canonicalJson[i] == '}') { ++i; return true; }
                        return false;
                    }
                }
                if (c == '[')
                {
                    ++i;
                    skipWs();
                    if (i < canonicalJson.size() && canonicalJson[i] == ']') { ++i; return true; }
                    for (;;)
                    {
                        if (!self(self)) return false;
                        skipWs();
                        if (i < canonicalJson.size() && canonicalJson[i] == ',') { ++i; continue; }
                        if (i < canonicalJson.size() && canonicalJson[i] == ']') { ++i; return true; }
                        return false;
                    }
                }
                while (i < canonicalJson.size() &&
                       canonicalJson[i] != ',' && canonicalJson[i] != '}' &&
                       canonicalJson[i] != ']' && canonicalJson[i] != ' ')
                {
                    ++i;
                }
                return true;
            };

            skipWs();
            if (i >= canonicalJson.size() || canonicalJson[i] != '{')
            {
                errorEn = "Expected top-level JSON object.";
                return false;
            }
            ++i;
            skipWs();
            if (i < canonicalJson.size() && canonicalJson[i] == '}') return true;
            for (;;)
            {
                skipWs();
                std::string key;
                if (!parseString(key))
                {
                    errorEn = "Malformed JSON object key.";
                    return false;
                }
                keysOut.push_back(std::move(key));
                skipWs();
                if (i >= canonicalJson.size() || canonicalJson[i] != ':')
                {
                    errorEn = "Expected ':' after JSON key.";
                    return false;
                }
                ++i;
                if (!skipValue(skipValue))
                {
                    errorEn = "Malformed JSON value.";
                    return false;
                }
                skipWs();
                if (i < canonicalJson.size() && canonicalJson[i] == ',') { ++i; continue; }
                if (i < canonicalJson.size() && canonicalJson[i] == '}') return true;
                errorEn = "Expected ',' or '}' in JSON object.";
                return false;
            }
        }

        bool ParseCsv(std::string_view csvBytes,
                      std::vector<std::vector<std::string>>& rowsOut,
                      std::string& errorEn)
        {
            rowsOut.clear();
            if (csvBytes.empty())
            {
                errorEn = "CSV file is empty.";
                return false;
            }
            if (!IsValidUtf8NoBom(csvBytes, errorEn))
                return false;

            std::vector<std::string> currentRow;
            std::string currentCell;
            bool inQuotes = false;
            std::size_t i = 0;

            while (i < csvBytes.size())
            {
                char c = csvBytes[i];
                if (inQuotes)
                {
                    if (c == '"')
                    {
                        if (i + 1 < csvBytes.size() && csvBytes[i + 1] == '"')
                        {
                            currentCell.push_back('"');
                            i += 2;
                        }
                        else
                        {
                            inQuotes = false;
                            ++i;
                        }
                    }
                    else
                    {
                        currentCell.push_back(c);
                        ++i;
                    }
                }
                else
                {
                    if (c == '"')
                    {
                        if (!currentCell.empty())
                        {
                            errorEn = "Unexpected quote inside unquoted CSV field.";
                            return false;
                        }
                        inQuotes = true;
                        ++i;
                    }
                    else if (c == ',')
                    {
                        currentRow.push_back(std::move(currentCell));
                        currentCell.clear();
                        ++i;
                    }
                    else if (c == '\r' || c == '\n')
                    {
                        if (c == '\r' && i + 1 < csvBytes.size() && csvBytes[i + 1] == '\n') ++i;
                        currentRow.push_back(std::move(currentCell));
                        currentCell.clear();
                        rowsOut.push_back(std::move(currentRow));
                        currentRow.clear();
                        ++i;
                    }
                    else
                    {
                        currentCell.push_back(c);
                        ++i;
                    }
                }
            }

            if (inQuotes)
            {
                errorEn = "Unterminated quoted field in CSV.";
                return false;
            }
            if (!currentCell.empty() || !currentRow.empty())
            {
                currentRow.push_back(std::move(currentCell));
                rowsOut.push_back(std::move(currentRow));
            }
            if (rowsOut.empty())
            {
                errorEn = "CSV contains no rows.";
                return false;
            }
            std::size_t const expectedCols = rowsOut[0].size();
            if (expectedCols == 0)
            {
                errorEn = "CSV header row has zero columns.";
                return false;
            }
            for (std::size_t r = 1; r < rowsOut.size(); ++r)
            {
                if (rowsOut[r].size() != expectedCols)
                {
                    errorEn = "CSV row " + std::to_string(r + 1) + " has " +
                              std::to_string(rowsOut[r].size()) + " columns, expected " +
                              std::to_string(expectedCols) + ".";
                    return false;
                }
            }
            return true;
        }

        std::string TrimCopy(std::string_view s)
        {
            std::size_t a = 0;
            while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r')) ++a;
            std::size_t b = s.size();
            while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r')) --b;
            return std::string(s.substr(a, b - a));
        }

        std::size_t CountWords(std::string_view s)
        {
            std::size_t words = 0;
            bool inWord = false;
            for (char c : s)
            {
                bool sep = (c == ' ' || c == '\t' || c == '\r' || c == '\n');
                if (sep) inWord = false;
                else if (!inWord) { inWord = true; ++words; }
            }
            return words;
        }
    }

    char const* WorkKindText(WorkKind kind) noexcept
    {
        switch (kind)
        {
        case WorkKind::SoftwareCode:   return "SOFTWARE_CODE";
        case WorkKind::DocumentReport: return "DOCUMENT_REPORT";
        case WorkKind::DataTransform:  return "DATA_TRANSFORM";
        }
        return "SOFTWARE_CODE";
    }

    char const* ValidationStateText(ValidationState state) noexcept
    {
        switch (state)
        {
        case ValidationState::Pending:       return "PENDING";
        case ValidationState::Running:       return "RUNNING";
        case ValidationState::Pass:          return "PASS";
        case ValidationState::Fail:          return "FAIL";
        case ValidationState::Inconclusive:  return "INCONCLUSIVE";
        case ValidationState::Blocked:       return "BLOCKED";
        case ValidationState::NotApplicable: return "NOT_APPLICABLE";
        case ValidationState::Stale:         return "STALE";
        }
        return "INCONCLUSIVE";
    }

    char const* CriterionVerdictText(CriterionVerdict verdict) noexcept
    {
        switch (verdict)
        {
        case CriterionVerdict::Pass:          return "PASS";
        case CriterionVerdict::Fail:          return "FAIL";
        case CriterionVerdict::Inconclusive:  return "INCONCLUSIVE";
        case CriterionVerdict::Blocked:       return "BLOCKED";
        case CriterionVerdict::NotApplicable: return "NOT_APPLICABLE";
        }
        return "INCONCLUSIVE";
    }

    char const* OracleClassText(OracleClass oracleClass) noexcept
    {
        switch (oracleClass)
        {
        case OracleClass::ArtifactIntegrity:   return "ARTIFACT_INTEGRITY";
        case OracleClass::DocumentStructure:   return "DOCUMENT_STRUCTURE";
        case OracleClass::DataSchemaIntegrity: return "DATA_SCHEMA_INTEGRITY";
        case OracleClass::EnglishProseOnly:    return "ENGLISH_PROSE_ONLY";
        case OracleClass::CitationVerification: return "CITATION_VERIFICATION";
        case OracleClass::BuildCompile:        return "BUILD_COMPILE";
        case OracleClass::UnitIntegrationTest: return "UNIT_INTEGRATION_TEST";
        case OracleClass::RuntimeE2E:          return "RUNTIME_E2E";
        case OracleClass::CustomDeterministic: return "CUSTOM_DETERMINISTIC";
        }
        return "ARTIFACT_INTEGRITY";
    }

    char const* FailureClassText(FailureClass failureClass) noexcept
    {
        switch (failureClass)
        {
        case FailureClass::None:                   return "NONE";
        case FailureClass::CodeOrTest:             return "CODE_OR_TEST";
        case FailureClass::IntegrationConflict:    return "INTEGRATION_CONFLICT";
        case FailureClass::StaleContext:           return "STALE_CONTEXT";
        case FailureClass::DependencyOrToolchain:  return "DEPENDENCY_OR_TOOLCHAIN";
        case FailureClass::CliOrProvider:          return "CLI_OR_PROVIDER";
        case FailureClass::PolicyOrScope:          return "POLICY_OR_SCOPE";
        case FailureClass::ExternalEnvironment:    return "EXTERNAL_ENVIRONMENT";
        case FailureClass::EnglishPolicyViolation: return "ENGLISH_POLICY_VIOLATION";
        case FailureClass::Unknown:                return "UNKNOWN";
        }
        return "UNKNOWN";
    }

    char const* RepairStateText(RepairState state) noexcept
    {
        switch (state)
        {
        case RepairState::Diagnosed:    return "DIAGNOSED";
        case RepairState::Planned:      return "PLANNED";
        case RepairState::Authorized:   return "AUTHORIZED";
        case RepairState::Running:      return "RUNNING";
        case RepairState::Revalidating: return "REVALIDATING";
        case RepairState::Succeeded:    return "SUCCEEDED";
        case RepairState::Failed:       return "FAILED";
        case RepairState::Blocked:      return "BLOCKED";
        case RepairState::Cancelled:    return "CANCELLED";
        }
        return "BLOCKED";
    }

    void AcceptanceEvidenceMatrix::invalidate(std::string const& reasonEn)
    {
        stale = true;
        for (auto& r : results)
        {
            r.state = ValidationState::Stale;
            if (!reasonEn.empty())
                r.diagnosticEn = "Stale validation invalidated: " + reasonEn;
        }
    }

    bool AcceptanceEvidenceMatrix::allBlockingPassed() const noexcept
    {
        if (stale) return false;
        if (conflicts.hasConflict) return false;
        if (results.empty()) return false;
        bool hasAnyBlocking = false;
        for (auto const& r : results)
        {
            if (r.state == ValidationState::Stale) return false;
            if (!r.blocking) continue;
            hasAnyBlocking = true;
            if (r.verdict != CriterionVerdict::Pass && r.verdict != CriterionVerdict::NotApplicable)
                return false;
        }
        return hasAnyBlocking && unresolvedDisagreements.empty();
    }

    std::string AcceptanceEvidenceMatrix::englishSummaryEn() const
    {
        std::size_t passCount = 0;
        std::size_t failCount = 0;
        std::size_t inconclusiveCount = 0;
        std::size_t blockedCount = 0;
        std::size_t naCount = 0;
        for (auto const& r : results)
        {
            switch (r.verdict)
            {
            case CriterionVerdict::Pass: ++passCount; break;
            case CriterionVerdict::Fail: ++failCount; break;
            case CriterionVerdict::Inconclusive: ++inconclusiveCount; break;
            case CriterionVerdict::Blocked: ++blockedCount; break;
            case CriterionVerdict::NotApplicable: ++naCount; break;
            }
        }
        std::ostringstream oss;
        oss << "Validation matrix (" << WorkKindText(workKind) << "): "
            << passCount << " PASS, " << failCount << " FAIL, "
            << inconclusiveCount << " INCONCLUSIVE, " << blockedCount << " BLOCKED, "
            << naCount << " NOT_APPLICABLE";
        if (stale) oss << " [STALE]";
        if (conflicts.hasConflict) oss << " [CONFLICT: " << conflicts.reasonEn << "]";
        if (!unresolvedDisagreements.empty())
        {
            oss << "; " << unresolvedDisagreements.size() << " unresolved disagreement(s)/failure(s)";
        }
        oss << ".";
        return oss.str();
    }

    bool ValidationRepairEngine::CheckEnglishProseOnly(std::string_view text,
                                                       std::vector<std::string> const& allowedTechnicalTokens,
                                                       std::string& diagnosticEn)
    {
        return ValidateEnglishDocumentProse(text, allowedTechnicalTokens, diagnosticEn);
    }

    OracleAdequacyReview ValidationRepairEngine::ReviewOracleAdequacy(ValidationCriterion const& criterion,
                                                                      WorkKind taskWorkKind)
    {
        OracleAdequacyReview review;
        review.criterionId = criterion.criterionId;

        bool const isSoftwareOracle =
            criterion.oracleClass == OracleClass::BuildCompile ||
            criterion.oracleClass == OracleClass::UnitIntegrationTest ||
            criterion.oracleClass == OracleClass::RuntimeE2E;

        if (isSoftwareOracle && taskWorkKind != WorkKind::SoftwareCode)
        {
            review.adequate = true; // Marked NOT_APPLICABLE cleanly by task-kind separation
            review.reasonEn = "Software build/test oracle is outside the task's WorkKind and resolves to NOT_APPLICABLE.";
            return review;
        }

        if (criterion.customOracle)
        {
            review.adequate = true;
            review.reasonEn = "Custom deterministic oracle supplied.";
            return review;
        }

        switch (criterion.oracleClass)
        {
        case OracleClass::ArtifactIntegrity:
            if (criterion.targetRelativePaths.empty())
            {
                review.adequate = false;
                review.reasonEn = "ArtifactIntegrity oracle names no target relative paths.";
                review.coverageGaps.push_back("Missing targetRelativePaths");
                return review;
            }
            review.adequate = true;
            review.reasonEn = "ArtifactIntegrity oracle verifies exact bytes and SHA-256 digests.";
            return review;

        case OracleClass::DocumentStructure:
        case OracleClass::EnglishProseOnly:
            if (criterion.targetRelativePaths.empty())
            {
                review.adequate = false;
                review.reasonEn = "Document oracle requires at least one target relative path.";
                review.coverageGaps.push_back("Missing targetRelativePaths");
                return review;
            }
            review.adequate = true;
            review.reasonEn = "Document/English oracle verifies file content, headings, and English-only rules without invoking a software build gate.";
            return review;

        case OracleClass::DataSchemaIntegrity:
            if (criterion.targetRelativePaths.empty() || !criterion.dataSpec.has_value())
            {
                review.adequate = false;
                review.reasonEn = "DataSchemaIntegrity oracle requires targetRelativePaths and DataOracleSpec.";
                review.coverageGaps.push_back("Missing DataOracleSpec or target paths");
                return review;
            }
            review.adequate = true;
            review.reasonEn = "DataSchemaIntegrity oracle checks strict JSON/CSV structure without invoking a software build gate.";
            return review;

        case OracleClass::CitationVerification:
            review.adequate = true;
            review.reasonEn = "CitationVerification oracle checks manifest citations against observed artifact hashes.";
            return review;

        case OracleClass::BuildCompile:
        case OracleClass::UnitIntegrationTest:
        case OracleClass::RuntimeE2E:
            if (!criterion.commandSpec.has_value() || criterion.commandSpec->executablePath.empty())
            {
                review.adequate = false;
                review.reasonEn = "Software execution oracle lacks an executable CommandOracleSpec.";
                review.coverageGaps.push_back("Missing executablePath in CommandOracleSpec");
                return review;
            }
            review.adequate = true;
            review.reasonEn = "Software execution oracle runs controller-owned process via ExecutionKernel and validates exit code/output.";
            return review;

        case OracleClass::CustomDeterministic:
            review.adequate = false;
            review.reasonEn = "CustomDeterministic oracle callback was not provided.";
            review.coverageGaps.push_back("Missing customOracle callback");
            return review;
        }
        return review;
    }

    AcceptanceConflictAssessment ValidationRepairEngine::AssessCriteriaConflicts(
        std::vector<ValidationCriterion> const& criteria)
    {
        AcceptanceConflictAssessment assessment;

        for (std::size_t i = 0; i < criteria.size(); ++i)
        {
            auto const& a = criteria[i];
            if (a.documentSpec.has_value())
            {
                for (auto const& req : a.documentSpec->requiredSubstrings)
                {
                    for (auto const& forb : a.documentSpec->forbiddenSubstrings)
                    {
                        if (req == forb)
                        {
                            assessment.hasConflict = true;
                            assessment.conflictingCriterionIds.push_back(a.criterionId);
                            assessment.reasonEn = "Criterion " + a.criterionId +
                                " both requires and forbids substring '" + req + "'.";
                            return assessment;
                        }
                    }
                }
            }

            for (std::size_t j = i + 1; j < criteria.size(); ++j)
            {
                auto const& b = criteria[j];
                bool sharesTarget = false;
                for (auto const& pa : a.targetRelativePaths)
                {
                    for (auto const& pb : b.targetRelativePaths)
                    {
                        if (pa == pb) { sharesTarget = true; break; }
                    }
                    if (sharesTarget) break;
                }
                if (!sharesTarget) continue;

                if (a.documentSpec.has_value() && b.documentSpec.has_value())
                {
                    for (auto const& req : a.documentSpec->requiredSubstrings)
                    {
                        for (auto const& forb : b.documentSpec->forbiddenSubstrings)
                        {
                            if (req == forb)
                            {
                                assessment.hasConflict = true;
                                assessment.conflictingCriterionIds = { a.criterionId, b.criterionId };
                                assessment.reasonEn = "Conflicting document criteria on shared target: " +
                                    a.criterionId + " requires '" + req + "' while " + b.criterionId + " forbids it.";
                                return assessment;
                            }
                        }
                    }
                    for (auto const& req : b.documentSpec->requiredSubstrings)
                    {
                        for (auto const& forb : a.documentSpec->forbiddenSubstrings)
                        {
                            if (req == forb)
                            {
                                assessment.hasConflict = true;
                                assessment.conflictingCriterionIds = { a.criterionId, b.criterionId };
                                assessment.reasonEn = "Conflicting document criteria on shared target: " +
                                    b.criterionId + " requires '" + req + "' while " + a.criterionId + " forbids it.";
                                return assessment;
                            }
                        }
                    }
                }

                if (a.dataSpec.has_value() && b.dataSpec.has_value())
                {
                    if (ToLowerAscii(a.dataSpec->format) != ToLowerAscii(b.dataSpec->format))
                    {
                        assessment.hasConflict = true;
                        assessment.conflictingCriterionIds = { a.criterionId, b.criterionId };
                        assessment.reasonEn = "Conflicting data formats on shared target between " +
                            a.criterionId + " (" + a.dataSpec->format + ") and " +
                            b.criterionId + " (" + b.dataSpec->format + ").";
                        return assessment;
                    }
                }
            }
        }
        return assessment;
    }

    CriterionCheckResult ValidationRepairEngine::EvaluateCriterion(
        WorkKind taskWorkKind,
        fs::path const& workspaceRoot,
        evidence::EvidenceManifest const& manifest,
        ValidationCriterion const& criterion)
    {
        CriterionCheckResult res;
        res.criterionId = criterion.criterionId;
        res.requirementId = criterion.requirementId;
        res.oracleClass = criterion.oracleClass;
        res.blocking = criterion.blocking;
        res.evaluatedDigest = manifest.manifestDigest;
        res.observedAtUtc = evidence::CurrentUtcTimestampMs();
        res.adequacy = ReviewOracleAdequacy(criterion, taskWorkKind);

        auto finalize = [&](CriterionVerdict verdict,
                            ValidationState state,
                            FailureClass fc,
                            std::string diagnostic) -> CriterionCheckResult
        {
            res.verdict = verdict;
            res.state = state;
            res.failureClass = fc;
            res.diagnosticEn = std::move(diagnostic);
            if (verdict == CriterionVerdict::Fail || verdict == CriterionVerdict::Inconclusive ||
                verdict == CriterionVerdict::Blocked)
            {
                res.failureSignature = ComputeFailureSignature(res.criterionId, fc, res.diagnosticEn);
            }
            return res;
        };

        // Pre-declared NOT_APPLICABLE requires verified justification
        if (!criterion.notApplicableJustificationEn.empty())
        {
            return finalize(CriterionVerdict::NotApplicable, ValidationState::NotApplicable,
                            FailureClass::None, criterion.notApplicableJustificationEn);
        }

        // Separate software build/test gates from DocumentReport / DataTransform tasks!
        bool const isSoftwareOracle =
            criterion.oracleClass == OracleClass::BuildCompile ||
            criterion.oracleClass == OracleClass::UnitIntegrationTest ||
            criterion.oracleClass == OracleClass::RuntimeE2E;

        if (isSoftwareOracle && taskWorkKind != WorkKind::SoftwareCode)
        {
            return finalize(
                CriterionVerdict::NotApplicable,
                ValidationState::NotApplicable,
                FailureClass::None,
                std::string("Software build/test oracle is not applicable to ") +
                    WorkKindText(taskWorkKind) + " task.");
        }

        if (!res.adequacy.adequate)
        {
            return finalize(CriterionVerdict::Inconclusive, ValidationState::Inconclusive,
                            FailureClass::Unknown,
                            "Oracle adequacy check failed: " + res.adequacy.reasonEn);
        }

        if (criterion.customOracle)
        {
            CriterionCheckResult customRes = criterion.customOracle(workspaceRoot, manifest);
            customRes.criterionId = criterion.criterionId;
            customRes.requirementId = criterion.requirementId;
            customRes.blocking = criterion.blocking;
            customRes.adequacy = res.adequacy;
            if (customRes.observedAtUtc.empty()) customRes.observedAtUtc = res.observedAtUtc;
            if (customRes.evaluatedDigest.empty()) customRes.evaluatedDigest = manifest.manifestDigest;
            if ((customRes.verdict == CriterionVerdict::Fail ||
                 customRes.verdict == CriterionVerdict::Inconclusive ||
                 customRes.verdict == CriterionVerdict::Blocked) &&
                customRes.failureSignature.empty())
            {
                customRes.failureSignature = ComputeFailureSignature(
                    customRes.criterionId, customRes.failureClass, customRes.diagnosticEn);
            }
            return customRes;
        }

        // Deduplicate evidence references for target paths
        auto recordEvidenceRef = [&](evidence::ArtifactEvidence const& ev)
        {
            if (std::find(res.evidenceRefs.begin(), res.evidenceRefs.end(), ev.sha256) == res.evidenceRefs.end() &&
                !ev.sha256.empty())
            {
                res.evidenceRefs.push_back(ev.sha256);
            }
        };

        switch (criterion.oracleClass)
        {
        case OracleClass::ArtifactIntegrity:
        {
            for (auto const& rel : criterion.targetRelativePaths)
            {
                auto found = manifest.findByRelativePath(rel);
                if (!found.has_value() || !found->isObserved)
                {
                    return finalize(CriterionVerdict::Fail, ValidationState::Fail,
                                    FailureClass::CodeOrTest,
                                    "Required artifact missing or unobserved in manifest: " + rel);
                }
                fs::path resolved;
                std::string err;
                if (!evidence::EvidenceEngine::CheckSafeWorkspacePath(workspaceRoot, found->provenance.relativePath, resolved, err))
                {
                    return finalize(CriterionVerdict::Blocked, ValidationState::Blocked,
                                    FailureClass::PolicyOrScope, err);
                }
                auto verify = evidence::EvidenceEngine::VerifyEvidenceBytes(*found, resolved);
                if (!verify.ok())
                {
                    return finalize(CriterionVerdict::Fail, ValidationState::Fail,
                                    FailureClass::StaleContext, verify.diagnosticEn);
                }
                recordEvidenceRef(*found);
            }
            return finalize(CriterionVerdict::Pass, ValidationState::Pass, FailureClass::None,
                            "All " + std::to_string(criterion.targetRelativePaths.size()) +
                            " target artifact(s) verified by SHA-256 and byte length.");
        }

        case OracleClass::DocumentStructure:
        case OracleClass::EnglishProseOnly:
        {
            DocumentOracleSpec const spec = criterion.documentSpec.value_or(DocumentOracleSpec{});
            for (auto const& rel : criterion.targetRelativePaths)
            {
                auto found = manifest.findByRelativePath(rel);
                if (!found.has_value() || !found->isObserved)
                {
                    return finalize(CriterionVerdict::Fail, ValidationState::Fail,
                                    FailureClass::CodeOrTest,
                                    "Document target missing from manifest: " + rel);
                }
                recordEvidenceRef(*found);

                fs::path resolved;
                std::string err;
                if (!evidence::EvidenceEngine::CheckSafeWorkspacePath(workspaceRoot, found->provenance.relativePath, resolved, err))
                {
                    return finalize(CriterionVerdict::Blocked, ValidationState::Blocked,
                                    FailureClass::PolicyOrScope, err);
                }

                std::string bytes;
                if (!ReadFileBytes(resolved, bytes, err))
                {
                    return finalize(CriterionVerdict::Inconclusive, ValidationState::Inconclusive,
                                    FailureClass::ExternalEnvironment, err);
                }

                if (spec.requireNonEmpty && TrimCopy(bytes).empty())
                {
                    return finalize(CriterionVerdict::Fail, ValidationState::Fail,
                                    FailureClass::CodeOrTest,
                                    "Document file is empty: " + rel);
                }
                if (spec.requireValidUtf8NoBom && !IsValidUtf8NoBom(bytes, err))
                {
                    return finalize(CriterionVerdict::Fail, ValidationState::Fail,
                                    FailureClass::CodeOrTest,
                                    "Document UTF-8 check failed for " + rel + ": " + err);
                }

                if (spec.requireEnglishOnly || criterion.oracleClass == OracleClass::EnglishProseOnly)
                {
                    std::string engDiag;
                    if (!CheckEnglishProseOnly(bytes, spec.allowedTechnicalTokens, engDiag))
                    {
                        return finalize(CriterionVerdict::Fail, ValidationState::Fail,
                                        FailureClass::EnglishPolicyViolation,
                                        "English-only product gate failed for " + rel + ": " + engDiag);
                    }
                }

                if (spec.minWordCount > 0)
                {
                    std::size_t wc = CountWords(bytes);
                    if (wc < spec.minWordCount)
                    {
                        return finalize(CriterionVerdict::Fail, ValidationState::Fail,
                                        FailureClass::CodeOrTest,
                                        "Document word count (" + std::to_string(wc) + ") is below required minimum (" +
                                        std::to_string(spec.minWordCount) + ") in " + rel + ".");
                    }
                }

                if (!spec.requiredHeadings.empty())
                {
                    std::vector<std::string> headings;
                    std::istringstream iss(bytes);
                    std::string line;
                    while (std::getline(iss, line))
                    {
                        std::string trimmed = TrimCopy(line);
                        if (!trimmed.empty() && trimmed.front() == '#')
                            headings.push_back(std::move(trimmed));
                    }
                    for (auto const& reqH : spec.requiredHeadings)
                    {
                        bool matched = false;
                        for (auto const& h : headings)
                        {
                            if (h == reqH || h.find(reqH) != std::string::npos)
                            {
                                matched = true;
                                break;
                            }
                        }
                        if (!matched)
                        {
                            return finalize(CriterionVerdict::Fail, ValidationState::Fail,
                                            FailureClass::CodeOrTest,
                                            "Required heading '" + reqH + "' missing in " + rel + ".");
                        }
                    }
                }

                for (auto const& reqSub : spec.requiredSubstrings)
                {
                    if (bytes.find(reqSub) == std::string::npos)
                    {
                        return finalize(CriterionVerdict::Fail, ValidationState::Fail,
                                        FailureClass::CodeOrTest,
                                        "Required content '" + reqSub + "' missing in " + rel + ".");
                    }
                }
                for (auto const& forbSub : spec.forbiddenSubstrings)
                {
                    if (bytes.find(forbSub) != std::string::npos)
                    {
                        return finalize(CriterionVerdict::Fail, ValidationState::Fail,
                                        FailureClass::CodeOrTest,
                                        "Forbidden content '" + forbSub + "' present in " + rel + ".");
                    }
                }
            }
            return finalize(CriterionVerdict::Pass, ValidationState::Pass, FailureClass::None,
                            "Document/English-only checks passed for " +
                            std::to_string(criterion.targetRelativePaths.size()) + " file(s).");
        }

        case OracleClass::DataSchemaIntegrity:
        {
            DataOracleSpec const& spec = *criterion.dataSpec;
            std::string const fmt = ToLowerAscii(spec.format);
            for (auto const& rel : criterion.targetRelativePaths)
            {
                auto found = manifest.findByRelativePath(rel);
                if (!found.has_value() || !found->isObserved)
                {
                    return finalize(CriterionVerdict::Fail, ValidationState::Fail,
                                    FailureClass::CodeOrTest,
                                    "Data artifact missing from manifest: " + rel);
                }
                recordEvidenceRef(*found);

                fs::path resolved;
                std::string err;
                if (!evidence::EvidenceEngine::CheckSafeWorkspacePath(workspaceRoot, found->provenance.relativePath, resolved, err))
                {
                    return finalize(CriterionVerdict::Blocked, ValidationState::Blocked,
                                    FailureClass::PolicyOrScope, err);
                }

                std::string bytes;
                if (!ReadFileBytes(resolved, bytes, err))
                {
                    return finalize(CriterionVerdict::Inconclusive, ValidationState::Inconclusive,
                                    FailureClass::ExternalEnvironment, err);
                }

                if (fmt == "json")
                {
                    auto canon = mayasaba::canonical::Canonicalize(bytes);
                    if (!canon.ok())
                    {
                        return finalize(CriterionVerdict::Fail, ValidationState::Fail,
                                        FailureClass::CodeOrTest,
                                        "JSON schema/canonical validation failed for " + rel + ": " +
                                        mayasaba::canonical::ErrorCodeText(canon.error));
                    }
                    if (spec.requireCanonicalJson && canon.bytes != bytes)
                    {
                        return finalize(CriterionVerdict::Fail, ValidationState::Fail,
                                        FailureClass::CodeOrTest,
                                        "JSON file is not in mayasaba-jcs-1 canonical byte form: " + rel);
                    }
                    if (!spec.requiredJsonKeys.empty())
                    {
                        std::vector<std::string> keys;
                        if (!ExtractTopLevelJsonKeys(canon.bytes, keys, err))
                        {
                            return finalize(CriterionVerdict::Fail, ValidationState::Fail,
                                            FailureClass::CodeOrTest,
                                            "Could not inspect JSON keys in " + rel + ": " + err);
                        }
                        for (auto const& reqKey : spec.requiredJsonKeys)
                        {
                            if (std::find(keys.begin(), keys.end(), reqKey) == keys.end())
                            {
                                return finalize(CriterionVerdict::Fail, ValidationState::Fail,
                                                FailureClass::CodeOrTest,
                                                "Required JSON key '" + reqKey + "' missing in " + rel + ".");
                            }
                        }
                    }
                }
                else if (fmt == "csv")
                {
                    std::vector<std::vector<std::string>> rows;
                    if (!ParseCsv(bytes, rows, err))
                    {
                        return finalize(CriterionVerdict::Fail, ValidationState::Fail,
                                        FailureClass::CodeOrTest,
                                        "CSV integrity check failed for " + rel + ": " + err);
                    }
                    auto const& headers = rows[0];
                    for (auto const& reqCol : spec.requiredCsvColumns)
                    {
                        if (std::find(headers.begin(), headers.end(), reqCol) == headers.end())
                        {
                            return finalize(CriterionVerdict::Fail, ValidationState::Fail,
                                            FailureClass::CodeOrTest,
                                            "Required CSV column '" + reqCol + "' missing in " + rel + ".");
                        }
                    }
                    std::size_t const dataRows = rows.size() > 0 ? rows.size() - 1 : 0;
                    if (dataRows < spec.minDataRows)
                    {
                        return finalize(CriterionVerdict::Fail, ValidationState::Fail,
                                        FailureClass::CodeOrTest,
                                        "CSV data row count (" + std::to_string(dataRows) +
                                        ") below required minimum (" + std::to_string(spec.minDataRows) + ") in " + rel + ".");
                    }
                    if (spec.requireEnglishHeaders)
                    {
                        std::string headerJoined;
                        for (std::size_t c = 0; c < headers.size(); ++c)
                        {
                            if (c > 0) headerJoined.push_back(' ');
                            headerJoined += headers[c];
                        }
                        std::string engDiag;
                        if (!CheckEnglishProseOnly(headerJoined, {}, engDiag))
                        {
                            return finalize(CriterionVerdict::Fail, ValidationState::Fail,
                                            FailureClass::EnglishPolicyViolation,
                                            "CSV headers failed English-only check in " + rel + ": " + engDiag);
                        }
                    }
                }
                else
                {
                    return finalize(CriterionVerdict::Inconclusive, ValidationState::Inconclusive,
                                    FailureClass::Unknown,
                                    "Unsupported DataOracleSpec format: " + spec.format);
                }
            }
            return finalize(CriterionVerdict::Pass, ValidationState::Pass, FailureClass::None,
                            "Data schema integrity passed for " +
                            std::to_string(criterion.targetRelativePaths.size()) + " file(s).");
        }

        case OracleClass::CitationVerification:
        {
            if (manifest.citations.empty())
            {
                return finalize(CriterionVerdict::Inconclusive, ValidationState::Inconclusive,
                                FailureClass::Unknown,
                                "No citations recorded in manifest to verify.");
            }
            for (auto const& cit : manifest.citations)
            {
                if (!cit.verified)
                {
                    return finalize(CriterionVerdict::Fail, ValidationState::Fail,
                                    FailureClass::CodeOrTest,
                                    "Unverified citation for " + cit.relativePath + ": " + cit.diagnosticEn);
                }
                if (!cit.sha256.empty() &&
                    std::find(res.evidenceRefs.begin(), res.evidenceRefs.end(), cit.sha256) == res.evidenceRefs.end())
                {
                    res.evidenceRefs.push_back(cit.sha256);
                }
            }
            return finalize(CriterionVerdict::Pass, ValidationState::Pass, FailureClass::None,
                            "Verified " + std::to_string(manifest.citations.size()) + " citation(s).");
        }

        case OracleClass::BuildCompile:
        case OracleClass::UnitIntegrationTest:
        case OracleClass::RuntimeE2E:
        {
            CommandOracleSpec const& cmd = *criterion.commandSpec;
            mayasaba::kernel::Spec launchSpec;
            launchSpec.applicationPath = cmd.executablePath;
            launchSpec.arguments = cmd.arguments;
            launchSpec.workingDirectory = cmd.workingDirectory.empty() ? workspaceRoot.wstring() : cmd.workingDirectory;
            launchSpec.standardInput = cmd.standardInput;

            mayasaba::kernel::Limits limits;
            limits.wallClock = cmd.timeout;
            limits.maxCaptureBytes = cmd.maxCaptureBytes;

            auto proc = mayasaba::kernel::Launch(launchSpec, limits);
            auto outcome = proc.wait();

            ExecutionOutcomeSummary execSummary;
            execSummary.launched = (outcome.error != mayasaba::kernel::Error::ApplicationNotFound &&
                                    outcome.error != mayasaba::kernel::Error::EmptyApplicationPath &&
                                    outcome.error != mayasaba::kernel::Error::CreateProcessFailed);
            execSummary.processId = outcome.processId;
            execSummary.exitCode = outcome.exitCode;
            execSummary.exited = outcome.exited;
            execSummary.timedOut = outcome.timedOut;
            execSummary.elapsedMs = outcome.elapsed.count();
            execSummary.stdoutExcerpt = Excerpt(outcome.standardOutput);
            execSummary.stderrExcerpt = Excerpt(outcome.standardError);
            res.execution = execSummary;

            if (outcome.error == mayasaba::kernel::Error::ApplicationNotFound ||
                outcome.error == mayasaba::kernel::Error::EmptyApplicationPath)
            {
                return finalize(CriterionVerdict::Blocked, ValidationState::Blocked,
                                FailureClass::DependencyOrToolchain,
                                "Toolchain or test executable unavailable (" +
                                std::string(mayasaba::kernel::ErrorText(outcome.error)) + ").");
            }
            if (outcome.timedOut)
            {
                return finalize(CriterionVerdict::Fail, ValidationState::Fail,
                                FailureClass::ExternalEnvironment,
                                "Execution oracle timed out after " + std::to_string(outcome.elapsed.count()) + " ms.");
            }
            if (outcome.error != mayasaba::kernel::Error::None || !outcome.exited)
            {
                return finalize(CriterionVerdict::Fail, ValidationState::Fail,
                                FailureClass::ExternalEnvironment,
                                "Execution oracle did not exit cleanly: " +
                                std::string(mayasaba::kernel::ErrorText(outcome.error)) + ".");
            }
            if (outcome.exitCode != cmd.expectedExitCode)
            {
                return finalize(CriterionVerdict::Fail, ValidationState::Fail,
                                FailureClass::CodeOrTest,
                                "Execution exited with code " + std::to_string(outcome.exitCode) +
                                " (expected " + std::to_string(cmd.expectedExitCode) + "). Output: " +
                                Excerpt(outcome.standardOutput + outcome.standardError, 256));
            }
            if (!cmd.requiredStdoutSubstring.empty() &&
                outcome.standardOutput.find(cmd.requiredStdoutSubstring) == std::string::npos)
            {
                return finalize(CriterionVerdict::Fail, ValidationState::Fail,
                                FailureClass::CodeOrTest,
                                "Execution exited " + std::to_string(outcome.exitCode) +
                                " but lacked required stdout assertion '" + cmd.requiredStdoutSubstring + "'.");
            }
            if (!cmd.forbiddenStdoutSubstring.empty() &&
                outcome.standardOutput.find(cmd.forbiddenStdoutSubstring) != std::string::npos)
            {
                return finalize(CriterionVerdict::Fail, ValidationState::Fail,
                                FailureClass::CodeOrTest,
                                "Execution output contained forbidden substring '" + cmd.forbiddenStdoutSubstring + "'.");
            }

            return finalize(CriterionVerdict::Pass, ValidationState::Pass, FailureClass::None,
                            "Execution oracle passed with exit code " + std::to_string(outcome.exitCode) + ".");
        }

        case OracleClass::CustomDeterministic:
            break;
        }

        return finalize(CriterionVerdict::Inconclusive, ValidationState::Inconclusive,
                        FailureClass::Unknown, "Unhandled oracle class.");
    }

    AcceptanceEvidenceMatrix ValidationRepairEngine::EvaluateMatrix(
        std::string const& projectId,
        std::string const& taskId,
        std::string const& attemptId,
        WorkKind workKind,
        fs::path const& workspaceRoot,
        evidence::EvidenceManifest const& manifest,
        std::vector<ValidationCriterion> const& criteria,
        std::vector<std::string> const& externalDisagreements)
    {
        AcceptanceEvidenceMatrix matrix;
        matrix.matrixId = NewUuid();
        matrix.projectId = projectId;
        matrix.taskId = taskId;
        matrix.attemptId = attemptId;
        matrix.workKind = workKind;
        matrix.manifestDigest = manifest.manifestDigest;
        matrix.createdAtUtc = evidence::CurrentUtcTimestampMs();
        matrix.conflicts = AssessCriteriaConflicts(criteria);
        matrix.unresolvedDisagreements = externalDisagreements;

        matrix.results.reserve(criteria.size());
        for (auto const& c : criteria)
        {
            CriterionCheckResult r = EvaluateCriterion(workKind, workspaceRoot, manifest, c);
            if (r.verdict == CriterionVerdict::Fail ||
                r.verdict == CriterionVerdict::Inconclusive ||
                r.verdict == CriterionVerdict::Blocked)
            {
                matrix.unresolvedDisagreements.push_back(
                    r.criterionId + " [" + CriterionVerdictText(r.verdict) + "]: " + r.diagnosticEn);
            }
            matrix.results.push_back(std::move(r));
        }

        if (matrix.conflicts.hasConflict)
        {
            matrix.unresolvedDisagreements.push_back("Criteria conflict: " + matrix.conflicts.reasonEn);
        }

        return matrix;
    }

    RepairLoopResult ValidationRepairEngine::RunBoundedRepairLoop(
        evidence::CollectionRequest const& collectionRequest,
        WorkKind workKind,
        std::vector<ValidationCriterion> const& criteria,
        RepairPolicy const& policy,
        RepairProposalCallback const& proposeRepair,
        std::vector<std::string> const& externalDisagreements,
        RepairAttemptPersistCallback const& persistAttempt)
    {
        RepairLoopResult result;

        evidence::EvidenceManifest currentManifest = evidence::EvidenceEngine::CollectManifest(collectionRequest);
        AcceptanceEvidenceMatrix currentMatrix = EvaluateMatrix(
            collectionRequest.projectId,
            collectionRequest.taskId,
            collectionRequest.attemptId,
            workKind,
            collectionRequest.workspaceRoot,
            currentManifest,
            criteria,
            externalDisagreements);

        result.finalManifest = currentManifest;
        result.finalMatrix = currentMatrix;

        if (currentMatrix.allBlockingPassed())
        {
            result.finalState = RepairState::Succeeded;
            result.finalReasonEn = "All blocking criteria passed without repair.";
            return result;
        }

        if (currentMatrix.conflicts.hasConflict)
        {
            result.finalState = RepairState::Blocked;
            result.finalReasonEn = "Repair halted: conflicting acceptance criteria (" +
                                   currentMatrix.conflicts.reasonEn + ").";
            return result;
        }

        if (policy.maxRepairAttempts == 0)
        {
            result.finalState = RepairState::Blocked;
            result.finalReasonEn = "Repair budget is zero; failing criteria preserved as blocked.";
            return result;
        }

        std::string lastSignature = ComputeMatrixFailureSignature(currentMatrix);
        std::size_t lastFailingCount = CountFailingBlocking(currentMatrix);
        std::unordered_set<std::string> seenSignatureStrategyPairs;
        std::size_t consecutiveSameSignature = 0;
        std::size_t const maxSameSig = policy.maxIdenticalSignatures == 0 ? 1 : policy.maxIdenticalSignatures;

        auto persistRecord = [&](RepairAttemptRecord& rec) -> bool
        {
            if (!persistAttempt)
            {
                rec.persisted = false;
                return true;
            }
            std::string persistErr;
            if (!persistAttempt(rec, persistErr))
            {
                rec.persisted = false;
                result.attempts.push_back(rec);
                result.attemptsExecuted = result.attempts.size();
                result.finalState = RepairState::Blocked;
                result.finalReasonEn = "Repair halted: failed to persist attempt record (" +
                    (persistErr.empty() ? "storage refusal" : persistErr) + ").";
                return false;
            }
            rec.persisted = true;
            return true;
        };

        for (std::size_t attemptNum = 1; attemptNum <= policy.maxRepairAttempts; ++attemptNum)
        {
            // Find primary failing blocking criterion
            CriterionCheckResult const* primaryFail = nullptr;
            for (auto const& r : currentMatrix.results)
            {
                if (r.blocking && r.verdict != CriterionVerdict::Pass && r.verdict != CriterionVerdict::NotApplicable)
                {
                    primaryFail = &r;
                    break;
                }
            }
            if (!primaryFail)
            {
                // External disagreements alone block without code repair
                result.finalState = RepairState::Blocked;
                result.finalReasonEn = "Unresolved non-criterion disagreements remain; cannot auto-repair.";
                return result;
            }

            // Do not blindly rewrite source for non-code/non-repairable faults
            if ((primaryFail->failureClass == FailureClass::DependencyOrToolchain && !policy.allowToolchainRepair) ||
                primaryFail->failureClass == FailureClass::PolicyOrScope ||
                primaryFail->failureClass == FailureClass::IntegrationConflict)
            {
                result.finalState = RepairState::Blocked;
                result.finalReasonEn = "Repair halted for non-source fault (" +
                    std::string(FailureClassText(primaryFail->failureClass)) + "): " + primaryFail->diagnosticEn;
                return result;
            }

            FailureDiagnostic diag;
            diag.diagnosticId = NewUuid();
            diag.criterionId = primaryFail->criterionId;
            diag.failureClass = primaryFail->failureClass;
            diag.failureSignature = lastSignature;
            diag.firstFailingAttempt = attemptNum - 1;
            diag.baselineDigest = currentManifest.manifestDigest;
            diag.observedRootCauseEn = primaryFail->diagnosticEn;
            diag.falsifiableHypothesisEn = "Address criterion " + primaryFail->criterionId + " failure.";

            RepairProposalResult proposal = proposeRepair
                ? proposeRepair(diag, attemptNum, result.attempts)
                : RepairProposalResult{};

            if (proposal.cancelled)
            {
                RepairAttemptRecord rec;
                rec.attemptNumber = attemptNum;
                rec.state = RepairState::Cancelled;
                rec.diagnostic = diag;
                rec.failureSignature = lastSignature;
                rec.summaryEn = proposal.refusalReasonEn.empty()
                    ? "Repair attempt cancelled by controller authority."
                    : proposal.refusalReasonEn;
                if (!persistRecord(rec)) return result;
                result.attempts.push_back(std::move(rec));
                result.attemptsExecuted = result.attempts.size();
                result.finalState = RepairState::Cancelled;
                result.finalReasonEn = result.attempts.back().summaryEn;
                return result;
            }

            if (!proposal.proposed ||
                proposal.hypothesis.summaryEn.empty() ||
                proposal.hypothesis.expectedEffectEn.empty())
            {
                RepairAttemptRecord rec;
                rec.attemptNumber = attemptNum;
                rec.state = RepairState::Blocked;
                rec.diagnostic = diag;
                rec.failureSignature = lastSignature;
                rec.summaryEn = proposal.refusalReasonEn.empty()
                    ? "No falsifiable repair hypothesis proposed."
                    : proposal.refusalReasonEn;
                if (!persistRecord(rec)) return result;
                result.attempts.push_back(std::move(rec));
                result.attemptsExecuted = result.attempts.size();
                result.finalState = RepairState::Blocked;
                result.finalReasonEn = result.attempts.back().summaryEn;
                return result;
            }

            if (proposal.hypothesis.hypothesisId.empty())
                proposal.hypothesis.hypothesisId = NewUuid();
            if (proposal.hypothesis.strategyDigest.empty())
            {
                std::string strat = proposal.hypothesis.summaryEn + "|" + proposal.hypothesis.expectedEffectEn;
                proposal.hypothesis.strategyDigest = mayasaba::Sha256Hex(strat).value_or("");
            }

            std::string sigStrat = lastSignature + "|" + proposal.hypothesis.strategyDigest;
            if (policy.stopOnRepeatedSignature && !seenSignatureStrategyPairs.insert(sigStrat).second)
            {
                result.finalState = RepairState::Blocked;
                result.finalReasonEn = "Halted: repeated identical failure signature and repair strategy without progress.";
                return result;
            }

            RepairAttemptRecord rec;
            rec.attemptNumber = attemptNum;
            rec.diagnostic = diag;
            rec.hypothesis = proposal.hypothesis;

            std::string applyErr;
            if (!proposal.applyEdits || !proposal.applyEdits(collectionRequest.workspaceRoot, applyErr))
            {
                rec.state = RepairState::Failed;
                rec.editsApplied = false;
                rec.failureSignature = lastSignature;
                rec.summaryEn = "Repair edit application failed: " + applyErr;
                if (!persistRecord(rec)) return result;
                result.attempts.push_back(std::move(rec));
                result.attemptsExecuted = result.attempts.size();
                continue;
            }

            rec.editsApplied = true;
            evidence::CollectionRequest nextReq = collectionRequest;
            nextReq.attemptId = collectionRequest.attemptId + "-repair-" + std::to_string(attemptNum);
            currentManifest = evidence::EvidenceEngine::CollectManifest(nextReq);
            currentMatrix = EvaluateMatrix(
                nextReq.projectId,
                nextReq.taskId,
                nextReq.attemptId,
                workKind,
                nextReq.workspaceRoot,
                currentManifest,
                criteria,
                externalDisagreements);

            result.finalManifest = currentManifest;
            result.finalMatrix = currentMatrix;

            std::string const newSig = ComputeMatrixFailureSignature(currentMatrix);
            std::size_t const newFailCount = CountFailingBlocking(currentMatrix);
            rec.postRepairMatrix = currentMatrix;
            rec.failureSignature = newSig;
            rec.improved = (newFailCount < lastFailingCount) || (newSig != lastSignature);
            if (!rec.improved)
                ++consecutiveSameSignature;
            else
                consecutiveSameSignature = 0;
            rec.sameSignatureAttemptCount = consecutiveSameSignature;

            if (currentMatrix.allBlockingPassed())
            {
                rec.state = RepairState::Succeeded;
                rec.summaryEn = "Repair attempt " + std::to_string(attemptNum) + " passed all blocking and regression checks.";
                if (!persistRecord(rec)) return result;
                result.attempts.push_back(std::move(rec));
                result.attemptsExecuted = result.attempts.size();
                result.finalState = RepairState::Succeeded;
                result.finalReasonEn = "Repaired cleanly on attempt " + std::to_string(attemptNum) + ".";
                return result;
            }

            rec.state = RepairState::Failed;
            rec.summaryEn = "Repair attempt " + std::to_string(attemptNum) +
                            (rec.improved ? " changed failure state but did not pass all criteria."
                                          : " produced no objective improvement over prior signature.");
            if (!persistRecord(rec)) return result;
            result.attempts.push_back(std::move(rec));
            result.attemptsExecuted = result.attempts.size();

            if (policy.stopOnRepeatedSignature && !rec.improved && consecutiveSameSignature >= maxSameSig)
            {
                result.finalState = RepairState::Blocked;
                result.finalReasonEn = "Halted after attempt " + std::to_string(attemptNum) +
                    ": identical failure signature repeated " + std::to_string(consecutiveSameSignature) +
                    " time(s) without objective progress.";
                return result;
            }

            lastSignature = newSig;
            lastFailingCount = newFailCount;
        }

        result.finalState = RepairState::Blocked;
        result.finalReasonEn = "Bounded repair budget exhausted after " +
                               std::to_string(policy.maxRepairAttempts) + " attempt(s).";
        return result;
    }
}
