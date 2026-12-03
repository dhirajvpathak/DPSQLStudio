// Formatters.cpp - hand-written, dependency-free code formatters.
//
// Quality tiers (honest):
//   SQL / PL-SQL : full structural pretty-printer (clauses, joins, subqueries,
//                  CASE).  PL-SQL currently uses the SQL engine; BEGIN/END block
//                  indentation is a planned follow-up.
//   JSON / XML   : full from-scratch pretty-printers (proper nesting/indent).
//   C / C++ / Java / Perl : brace-driven re-indenter - fixes indentation levels
//                  from { } nesting while preserving your line breaks.  It does
//                  not re-wrap or align like clang-format (that is a much larger
//                  engine); it makes messy indentation clean and consistent.
//   Python       : whitespace tidy only (tabs->spaces, trailing-space strip,
//                  blank-line collapse).  Python indentation is *syntax*, so it
//                  cannot be safely re-derived from scratch the way braces can.
#include "Formatters.h"
#include <vector>
#include <cctype>

namespace fmt {

const char *langName(Lang l)
{
    switch (l) {
    case Lang::Sql:    return "SQL";
    case Lang::PlSql:  return "PL/SQL";
    case Lang::C:      return "C";
    case Lang::Cpp:    return "C++";
    case Lang::Java:   return "Java";
    case Lang::Perl:   return "Perl";
    case Lang::Python: return "Python";
    case Lang::Json:   return "JSON";
    case Lang::Xml:    return "XML";
    }
    return "Text";
}

// ============================ shared helpers ===============================
static std::string upperStr(const std::string &s)
{
    std::string o = s;
    for (char &c : o) c = (char)toupper((unsigned char)c);
    return o;
}

// ============================ SQL / PL-SQL =================================
static const char *kSqlKeywords[] = {
    "SELECT","FROM","WHERE","AND","OR","NOT","NULL","IS","IN","LIKE","BETWEEN",
    "GROUP","BY","HAVING","ORDER","ASC","DESC","INSERT","INTO","VALUES","UPDATE",
    "SET","DELETE","CREATE","TABLE","VIEW","INDEX","DROP","ALTER","ADD","COLUMN",
    "JOIN","INNER","LEFT","RIGHT","OUTER","FULL","ON","UNION","ALL","DISTINCT",
    "AS","COUNT","SUM","AVG","MIN","MAX","CASE","WHEN","THEN","ELSE","END",
    "COMMIT","ROLLBACK","GRANT","REVOKE","PRIMARY","KEY","FOREIGN","REFERENCES",
    "DEFAULT","CONSTRAINT","UNIQUE","CHECK","SEQUENCE","TRIGGER","PROCEDURE",
    "FUNCTION","PACKAGE","BEGIN","DECLARE","EXCEPTION","LOOP","FOR","WHILE","IF",
    "ELSIF","RETURN","NUMBER","VARCHAR2","CHAR","DATE","TIMESTAMP","CLOB","BLOB",
    "INTEGER","DUAL","EXISTS","WITH","OVER","PARTITION","ROWNUM","SYSDATE"
};
static bool isSqlKeyword(const std::string &u)
{
    for (auto k : kSqlKeywords) if (u == k) return true;
    return false;
}

struct SqlTok { std::string s; int kind; };   // 0 word, 1 string, 2 comment, 3 punct
static std::vector<SqlTok> sqlLex(const std::string &in)
{
    std::vector<SqlTok> t; size_t i = 0, n = in.size();
    while (i < n) {
        char c = in[i];
        if (c == '\'') { size_t s=i++; while(i<n){ if(in[i]=='\''){ if(i+1<n&&in[i+1]=='\''){i+=2;continue;} ++i; break;} ++i;} t.push_back({in.substr(s,i-s),1}); }
        else if (c == '"') { size_t s=i++; while(i<n&&in[i]!='"')++i; if(i<n)++i; t.push_back({in.substr(s,i-s),1}); }
        else if (c == '-' && i+1<n && in[i+1]=='-') { size_t s=i; while(i<n&&in[i]!='\n')++i; t.push_back({in.substr(s,i-s),2}); }
        else if (c == '/' && i+1<n && in[i+1]=='*') { size_t s=i; i+=2; while(i+1<n&&!(in[i]=='*'&&in[i+1]=='/'))++i; i=(i+1<n)?i+2:n; t.push_back({in.substr(s,i-s),2}); }
        else if (isalnum((unsigned char)c)||c=='_'||c=='$'||c=='#') { size_t s=i; while(i<n&&(isalnum((unsigned char)in[i])||in[i]=='_'||in[i]=='$'||in[i]=='#'))++i; t.push_back({in.substr(s,i-s),0}); }
        else if (isspace((unsigned char)c)) { while(i<n&&isspace((unsigned char)in[i]))++i; }
        else { t.push_back({std::string(1,c),3}); ++i; }
    }
    return t;
}

static std::string formatSql(const std::string &in)
{
    std::vector<SqlTok> raw = sqlLex(in);
    std::vector<SqlTok> t;
    for (size_t i=0;i<raw.size();++i){
        if (raw[i].kind==3 && raw[i].s.size()==1 && i+1<raw.size() && raw[i+1].kind==3 && raw[i+1].s.size()==1){
            std::string pair = raw[i].s + raw[i+1].s;
            static const char* ops[] = {"<=",">=","<>","!=","^=","||",":=","=>",".."};
            bool merged=false;
            for (auto o:ops) if (pair==o){ t.push_back({pair,3}); ++i; merged=true; break; }
            if (merged) continue;
        }
        t.push_back(raw[i]);
    }

    auto spaceBeforeParenKw = [](const std::string& u)->bool{
        static const char* kw[] = {"IN","EXISTS","VALUES","OVER","AND","OR","NOT","ON","FROM",
            "WHERE","HAVING","BY","BETWEEN","ALL","ANY","SOME","UNION","INTERSECT","MINUS","AS",
            "THEN","ELSE","WHEN","RETURNING","USING","SET","OUTER","GROUP","ORDER","CASE","LIKE","IS","RETURN"};
        for (auto k:kw) if (u==k) return true; return false;
    };

    const std::string UNIT = "    ";
    std::string out;
    int lvl=0, listIndent=-1, condIndent=-1, pendingNL=-1, inlineDepth=0, argIndent=-1;
    bool betweenPending=false;
    int blockDepth=0;     // PL/SQL BEGIN/IF/LOOP nesting (controls blank-line vs newline after ;)
    struct Frame { int lvl,listIndent,condIndent,closeIndent,argIndent; bool subquery,argbreak; };
    std::vector<Frame> st;
    std::vector<int> caseStack;

    auto trimSp = [&](){ while(!out.empty() && (out.back()==' '||out.back()=='\t')) out.pop_back(); };
    auto newline = [&](int ind){ trimSp(); if(!out.empty() && out.back()!='\n') out+='\n'; for(int i=0;i<ind;++i) out+=UNIT; };
    auto lastCh = [&]()->char{ return out.empty()?'\0':out.back(); };
    auto put = [&](const std::string& tk, bool noSpace=false){
        char p=lastCh();
        bool space = !(p=='\0'||p=='\n'||p==' '||p=='('||p=='.');
        if (!tk.empty() && (tk[0]=='.'||tk[0]==','||tk[0]==')'||tk[0]==';')) space=false;
        if (noSpace) space=false;
        if (space) out+=' ';
        out += tk;
    };
    auto curIndentUnits = [&]()->int{
        size_t nl=out.rfind('\n'); size_t s=(nl==std::string::npos)?0:nl+1;
        int sp=0; for(size_t j=s;j<out.size()&&out[j]==' ';++j)++sp; return sp/4;
    };
    auto prevSig = [&](size_t k)->std::string{ for(size_t j=k;j-->0;){ if(t[j].kind!=2) return upperStr(t[j].s);} return ""; };
    auto nextSig = [&](size_t k)->std::string{ for(size_t j=k+1;j<t.size();++j){ if(t[j].kind!=2) return upperStr(t[j].s);} return ""; };
    auto isJoinStart = [&](const std::string& u, const std::string& pu)->bool{
        if (u=="JOIN"||u=="INNER"||u=="LEFT"||u=="RIGHT"||u=="FULL"||u=="CROSS"){
            if (pu=="INNER"||pu=="LEFT"||pu=="RIGHT"||pu=="FULL"||pu=="CROSS"||pu=="OUTER") return false;
            return true;
        }
        return false;
    };
    // Decide whether a call's argument list (starting at the '(' at openIdx)
    // should break one-per-line. We break named-notation calls (the "=>" style
    // used for procedure/function APIs); positional calls like NVL/TO_CHAR stay
    // inline so short expressions aren't needlessly exploded.
    auto argListBreaks = [&](size_t openIdx)->bool{
        int depth=0; bool named=false; int commas=0; size_t len=0;
        for (size_t j=openIdx;j<t.size();++j){
            if (t[j].kind==2) continue;               // skip comments
            const std::string &x=t[j].s;
            if (x=="(") { depth++; }
            else if (x==")") { if(--depth==0) break; }
            else if (depth==1){
                if (x=="=>") named=true;
                else if (x==",") commas++;
            }
            len += x.size()+1;
            if (j-openIdx>2000) break;                 // safety bound
        }
        return (named && commas>=1) || (named && len>60);
    };

    for (size_t k=0;k<t.size();++k){
        int kind=t[k].kind; std::string s=t[k].s; std::string u=upperStr(s);
        std::string pu=prevSig(k);

        if (pendingNL>=0 && kind!=2){
            if (kind==0 && (u=="DISTINCT"||u=="ALL"||u=="UNIQUE")){ put(u); continue; }
            newline(pendingNL); pendingNL=-1;
        }

        if (kind==2){ if (s.rfind("--",0)==0){ int ci=curIndentUnits(); put(s); newline(ci); } else put(s); continue; }
        if (kind==1){ put(s); continue; }

        if (kind==0){
            bool top=(inlineDepth==0);
            if (u=="CASE"){ put("CASE"); caseStack.push_back(curIndentUnits()); continue; }
            if (u=="WHEN" && !caseStack.empty()){ newline(caseStack.back()+1); out+="WHEN"; continue; }
            if (u=="ELSE" && !caseStack.empty()){ newline(caseStack.back()+1); out+="ELSE"; continue; }
            if (u=="END"  && !caseStack.empty()){ newline(caseStack.back());   out+="END"; caseStack.pop_back(); continue; }

            if (top && (u=="GROUP"||u=="ORDER") && nextSig(k)=="BY"){ newline(lvl); out+=u+" BY"; ++k; listIndent=lvl+1; condIndent=-1; pendingNL=lvl+1; continue; }
            if (top && u=="SELECT"){ newline(lvl); out+="SELECT"; listIndent=lvl+1; condIndent=-1; pendingNL=lvl+1; continue; }
            if (top && u=="FROM"){
                if (pu=="DELETE"){ put("FROM"); listIndent=lvl+1; condIndent=-1; continue; }
                newline(lvl); out+="FROM"; listIndent=lvl+1; condIndent=-1; continue;
            }
            if (top && (u=="WHERE"||u=="HAVING")){ newline(lvl); out+=u; condIndent=lvl+1; listIndent=-1; continue; }
            if (top && u=="SET"){ newline(lvl); out+="SET"; listIndent=lvl+1; condIndent=-1; pendingNL=lvl+1; continue; }
            if (top && u=="VALUES"){ newline(lvl); out+="VALUES"; listIndent=-1; condIndent=-1; continue; }
            if (top && u=="RETURNING"){ newline(lvl); out+="RETURNING"; listIndent=lvl+1; condIndent=-1; continue; }
            if (top && (u=="UNION"||u=="INTERSECT"||u=="MINUS")){ newline(lvl); out+=u; listIndent=-1; condIndent=-1; continue; }
            if (top && (u=="CONNECT"||u=="START")){ newline(lvl); out+=u; listIndent=-1; condIndent=-1; continue; }
            if (top && (u=="INSERT"||u=="UPDATE"||u=="DELETE"||u=="MERGE"||u=="WITH")){ newline(lvl); out+=u; listIndent=-1; condIndent=-1; continue; }
            if (top && isJoinStart(u,pu)){ newline(lvl); out+=u; listIndent=-1; condIndent=-1; continue; }
            if (top && u=="ON"){ newline(lvl+1); out+="ON"; condIndent=lvl+1; continue; }
            if (u=="BETWEEN"){ put("BETWEEN"); betweenPending=true; continue; }
            if (u=="AND" && betweenPending){ put("AND"); betweenPending=false; continue; }
            if (top && (u=="AND"||u=="OR") && condIndent>=0){ newline(condIndent); out+=u; continue; }
            // --- PL/SQL block structure: keep BEGIN/IF/THEN/LOOP/END on their own
            //     indented lines (indent = nesting depth) instead of one long line. ---
            if (u=="DECLARE"){ newline(blockDepth); out+="DECLARE"; pendingNL=blockDepth+1; continue; }
            if (u=="BEGIN"){ newline(blockDepth); out+="BEGIN"; ++blockDepth; pendingNL=blockDepth; lvl=blockDepth; continue; }
            if (u=="END"){ if(blockDepth>0)--blockDepth; newline(blockDepth); out+="END"; lvl=blockDepth; continue; }
            if (u=="IF" && pu!="END"){ newline(blockDepth); out+="IF"; ++blockDepth; lvl=blockDepth; continue; }
            if (u=="THEN"){ put("THEN"); pendingNL=blockDepth; lvl=blockDepth; continue; }
            if (u=="ELSIF"){ newline(blockDepth-1); out+="ELSIF"; lvl=blockDepth; continue; }
            if (u=="ELSE" && caseStack.empty()){ newline(blockDepth-1); out+="ELSE"; pendingNL=blockDepth; lvl=blockDepth; continue; }
            if (u=="LOOP" && pu!="END"){ put("LOOP"); ++blockDepth; pendingNL=blockDepth; lvl=blockDepth; continue; }
            put(isSqlKeyword(u)?u:s);
            continue;
        }

        if (s==","){
            if (argIndent>=0){ trimSp(); out+=','; newline(argIndent); }
            else if (listIndent>=0 && inlineDepth==0){ trimSp(); out+=','; newline(listIndent); }
            else { trimSp(); out+=", "; }
            continue;
        }
        if (s=="("){
            std::string nx=nextSig(k); bool sub=(nx=="SELECT"||nx=="WITH");
            bool prevWord=false, prevClose=false;
            for (size_t j=k;j-->0;){ if(t[j].kind==2) continue; prevWord=(t[j].kind==0); prevClose=(t[j].kind==3&&t[j].s==")"); break; }
            bool attach = (prevWord||prevClose) && !spaceBeforeParenKw(pu);
            int ci=curIndentUnits();
            bool call = attach && prevWord && !sub;        // a function / procedure call
            bool brk  = call && argListBreaks(k);          // break its argument list?
            st.push_back({lvl,listIndent,condIndent,ci,argIndent,sub,brk});
            if (sub){ put("(", attach); lvl=ci+1; listIndent=-1; condIndent=-1; argIndent=-1; newline(lvl); }
            else if (brk){ put("(", attach); ++inlineDepth; listIndent=-1; condIndent=-1; argIndent=ci+1; newline(argIndent); }
            else { put("(", attach); ++inlineDepth; listIndent=-1; condIndent=-1; argIndent=-1; }
            continue;
        }
        if (s==")"){
            bool sub = !st.empty() && st.back().subquery;
            bool brk = !st.empty() && st.back().argbreak;
            int ci = st.empty()?0:st.back().closeIndent;
            if (sub){ newline(ci); out+=")"; }
            else if (brk){ newline(ci); out+=")"; if(inlineDepth>0)--inlineDepth; }
            else { trimSp(); out+=")"; if(inlineDepth>0)--inlineDepth; }
            if(!st.empty()){ lvl=st.back().lvl; listIndent=st.back().listIndent; condIndent=st.back().condIndent; argIndent=st.back().argIndent; st.pop_back(); }
            continue;
        }
        if (s==";"){ trimSp(); out+=";"; lvl=blockDepth; listIndent=-1; condIndent=-1; inlineDepth=0; argIndent=-1; betweenPending=false; st.clear(); caseStack.clear();
            if (blockDepth>0) pendingNL=blockDepth;          // next statement at block indent
            else { pendingNL=-1; out+="\n\n"; }              // blank line between top-level statements
            continue; }
        if (s=="||"){                                    // wrap long string concatenations
            size_t nlp = out.rfind('\n');
            int curLen = (int)(out.size() - (nlp==std::string::npos ? 0 : nlp+1));
            if (curLen > 80) { newline(curIndentUnits()+1); out+="||"; }   // continue on next line
            else put("||");
            continue;
        }
        put(s);
    }

    std::string res; size_t p=0; int blanks=0;
    while (p<=out.size()){
        size_t e=out.find('\n',p); if(e==std::string::npos) e=out.size();
        std::string line=out.substr(p,e-p);
        while(!line.empty() && (line.back()==' '||line.back()=='\t')) line.pop_back();
        if (line.empty()){ if(++blanks<=1) res+='\n'; }
        else { blanks=0; res+=line; res+='\n'; }
        if (e==out.size()) break; p=e+1;
    }
    size_t b=res.find_first_not_of("\n"); if(b!=std::string::npos) res=res.substr(b); else res.clear();
    while(!res.empty() && res.back()=='\n') res.pop_back();
    return res;
}

// ================================ JSON ====================================
static std::string formatJson(const std::string &in)
{
    std::string out; int depth=0; size_t i=0, n=in.size();
    const std::string U = "  ";                       // JSON convention: 2 spaces
    auto nl=[&](int d){ out+='\n'; for(int k=0;k<d;++k) out+=U; };
    while (i<n){
        char c=in[i];
        if (isspace((unsigned char)c)){ ++i; continue; }
        if (c=='"'){ size_t s=i++; while(i<n){ if(in[i]=='\\'){ i+=2; continue;} if(in[i]=='"'){++i;break;} ++i;} out+=in.substr(s,i-s); continue; }
        if (c=='{'||c=='['){
            char close = (c=='{')?'}':']';
            size_t j=i+1; while(j<n && isspace((unsigned char)in[j]))++j;
            if (j<n && in[j]==close){ out+=c; out+=close; i=j+1; continue; }   // empty {}/[]
            out+=c; ++depth; nl(depth); ++i; continue;
        }
        if (c=='}'||c==']'){ if(depth>0)--depth; nl(depth); out+=c; ++i; continue; }
        if (c==','){ out+=','; nl(depth); ++i; while(i<n&&isspace((unsigned char)in[i]))++i; continue; }
        if (c==':'){ out+=": "; ++i; while(i<n&&isspace((unsigned char)in[i]))++i; continue; }
        out+=c; ++i;                                    // number / true / false / null char
    }
    return out;
}

// ================================ XML =====================================
struct XmlTok { std::string s; int kind; };  // 0 text,1 open,2 close,3 self,4 other(<!-- ?  ! )
static std::vector<XmlTok> xmlLex(const std::string &in)
{
    std::vector<XmlTok> t; size_t i=0, n=in.size();
    auto rtrim=[](std::string s){ while(!s.empty()&&isspace((unsigned char)s.back())) s.pop_back(); size_t b=0; while(b<s.size()&&isspace((unsigned char)s[b]))++b; return s.substr(b); };
    while (i<n){
        if (in[i]=='<'){
            size_t s=i;
            if (in.compare(i,4,"<!--")==0){ size_t e=in.find("-->",i); i=(e==std::string::npos)?n:e+3; t.push_back({in.substr(s,i-s),4}); continue; }
            if (i+1<n && (in[i+1]=='?'||in[i+1]=='!')){ size_t e=in.find('>',i); i=(e==std::string::npos)?n:e+1; t.push_back({in.substr(s,i-s),4}); continue; }
            size_t e=in.find('>',i); if(e==std::string::npos){ t.push_back({in.substr(s),0}); break; }
            std::string tag=in.substr(s,e-s+1); i=e+1;
            int kind = 1;
            if (tag.size()>=2 && tag[1]=='/') kind=2;
            else if (tag.size()>=2 && tag[tag.size()-2]=='/') kind=3;
            t.push_back({tag,kind});
        } else {
            size_t s=i; while(i<n && in[i]!='<') ++i;
            std::string txt=rtrim(in.substr(s,i-s));
            if (!txt.empty()) t.push_back({txt,0});
        }
    }
    return t;
}
static std::string formatXml(const std::string &in)
{
    std::vector<XmlTok> t = xmlLex(in);
    std::string out; int depth=0; const std::string U="  ";
    auto nl=[&](int d){ if(!out.empty()) out+='\n'; for(int k=0;k<d;++k) out+=U; };
    for (size_t k=0;k<t.size();++k){
        const XmlTok &tk=t[k];
        if (tk.kind==2){ if(depth>0)--depth; nl(depth); out+=tk.s; continue; }
        if (tk.kind==1){
            // inline simple element:  <a>text</a>  on one line
            if (k+2<t.size() && t[k+1].kind==0 && t[k+2].kind==2){
                nl(depth); out+=tk.s; out+=t[k+1].s; out+=t[k+2].s; k+=2; continue;
            }
            nl(depth); out+=tk.s; ++depth; continue;
        }
        // self-closing, text, comment, PI, doctype
        nl(depth); out+=tk.s;
    }
    return out;
}

// ===================== C / C++ / Java / Perl re-indenter ===================
// Re-indents lines from { } ( ) [ ] nesting, string/comment aware. Preserves
// the user's line breaks; only the leading indentation is rewritten.
static std::string reindentBraces(const std::string &in, bool perl)
{
    // split into lines (handle \r\n and \n)
    std::vector<std::string> lines; { std::string cur;
        for (char c : in){ if(c=='\r') continue; if(c=='\n'){ lines.push_back(cur); cur.clear(); } else cur+=c; }
        lines.push_back(cur); }
    auto trim=[](const std::string&s){ size_t a=0,b=s.size(); while(a<b&&isspace((unsigned char)s[a]))++a; while(b>a&&isspace((unsigned char)s[b-1]))--b; return s.substr(a,b-a); };

    std::string out; int depth=0; bool inBlock=false; int blanks=0;
    for (std::string raw : lines){
        std::string line = trim(raw);
        if (line.empty() && !inBlock){ if(++blanks<=1) out+='\n'; continue; }
        blanks=0;

        // leading closers reduce this line's indent
        int thisIndent = depth;
        if (!inBlock){ size_t p=0; while(p<line.size() && (line[p]=='}'||line[p]==')'||line[p]==']')){ --thisIndent; ++p; } }
        if (thisIndent<0) thisIndent=0;

        bool preproc = (!inBlock && !line.empty() && line[0]=='#' && !perl);  // C/C++/Java directive
        // label / case / access-specifier dedent (cosmetic, C-family only)
        if (preproc) out += line;
        else { for(int k=0;k<thisIndent;++k) out+="    "; out+=line; }
        out += '\n';

        // update depth by scanning this line (string/char/comment aware)
        for (size_t i=0;i<line.size();++i){
            char c=line[i], nx=(i+1<line.size())?line[i+1]:'\0';
            if (inBlock){ if(c=='*'&&nx=='/'){ inBlock=false; ++i; } continue; }
            if (c=='/'&&nx=='*'){ inBlock=true; ++i; continue; }
            if (c=='/'&&nx=='/'){ break; }                 // // line comment (C/C++/Java)
            if (perl && c=='#'){ break; }                  // # line comment (Perl)
            if (c=='"'){ ++i; while(i<line.size()){ if(line[i]=='\\'){i+=2;continue;} if(line[i]=='"'){break;} ++i;} continue; }
            if (c=='\''){ ++i; while(i<line.size()){ if(line[i]=='\\'){i+=2;continue;} if(line[i]=='\''){break;} ++i;} continue; }
            if (c=='{'||c=='('||c=='[') ++depth;
            else if (c=='}'||c==')'||c==']'){ if(depth>0)--depth; }
        }
    }
    // strip leading/trailing blank lines
    size_t b=out.find_first_not_of("\n"); if(b!=std::string::npos) out=out.substr(b); else out.clear();
    while(!out.empty() && out.back()=='\n') out.pop_back();
    return out;
}

// ================================ Python ==================================
// Whitespace tidy only - see file header for why re-structuring is unsafe.
static std::string formatPython(const std::string &in)
{
    std::vector<std::string> lines; { std::string cur;
        for (char c : in){ if(c=='\r') continue; if(c=='\n'){ lines.push_back(cur); cur.clear(); } else cur+=c; }
        lines.push_back(cur); }
    std::string out; int blanks=0;
    for (std::string line : lines){
        // expand leading tabs to 4 spaces
        std::string lead; size_t i=0;
        for (; i<line.size() && (line[i]==' '||line[i]=='\t'); ++i) lead += (line[i]=='\t') ? "    " : " ";
        std::string body = line.substr(i);
        while(!body.empty() && (body.back()==' '||body.back()=='\t')) body.pop_back();
        std::string full = lead + body;
        if (full.empty()){ if(++blanks<=2) out+='\n'; continue; }   // allow up to 2 blanks (PEP8)
        blanks=0; out += full; out += '\n';
    }
    size_t b=out.find_first_not_of("\n"); if(b!=std::string::npos) out=out.substr(b); else out.clear();
    while(!out.empty() && out.back()=='\n') out.pop_back();
    return out;
}

// ============================== dispatch ==================================
std::string formatCode(const std::string &src, Lang lang)
{
    switch (lang) {
    case Lang::Sql:
    case Lang::PlSql:  return formatSql(src);
    case Lang::Json:   return formatJson(src);
    case Lang::Xml:    return formatXml(src);
    case Lang::Python: return formatPython(src);
    case Lang::Perl:   return reindentBraces(src, true);
    case Lang::C:
    case Lang::Cpp:
    case Lang::Java:   return reindentBraces(src, false);
    }
    return src;
}

} // namespace fmt
